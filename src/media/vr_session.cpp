/*
 * Tri_Player - OpenXR headset session and frame submission.
 *
 * Manages the OpenXR instance/session, headset and controller tracking,
 * swapchains, stereo frame rendering, alpha/opaque blend mode, and the
 * independent floating quad layers used by the VR interface.
 *
 * Notes:
 * - Session, swapchain, and graphics operations are tied to the thread that
 *   owns the application's OpenGL context.
 * - Video projection itself is rendered by vr_preview.cpp.
 */
#include "media/vr_session.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <unknwn.h>
#include <GL/gl.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_OPENGL
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "media/vr_preview.h"
#include "media/manga_scene_renderer.h"
#include "media/vr_controller_models.h"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#ifndef GL_MAJOR_VERSION
#define GL_MAJOR_VERSION 0x821B
#endif
#ifndef GL_MINOR_VERSION
#define GL_MINOR_VERSION 0x821C
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif
#ifndef GL_DRAW_FRAMEBUFFER_BINDING
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER 0x8D41
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB8_ALPHA8 0x8C43
#endif
#ifndef GL_FRAMEBUFFER_SRGB
#define GL_FRAMEBUFFER_SRGB 0x8DB9
#endif
#ifndef GL_TIME_ELAPSED
#define GL_TIME_ELAPSED 0x88BF
#endif
#ifndef GL_QUERY_RESULT
#define GL_QUERY_RESULT 0x8866
#endif
#ifndef GL_QUERY_RESULT_AVAILABLE
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#endif
#ifndef GL_CURRENT_PROGRAM
#define GL_CURRENT_PROGRAM 0x8B8D
#endif
#ifndef GL_ACTIVE_TEXTURE
#define GL_ACTIVE_TEXTURE 0x84E0
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_MAX_TEXTURE_SIZE
#define GL_MAX_TEXTURE_SIZE 0x0D33
#endif
#ifndef GL_UNPACK_ALIGNMENT
#define GL_UNPACK_ALIGNMENT 0x0CF5
#endif
#ifndef GL_REPEAT
#define GL_REPEAT 0x2901
#endif

namespace
{

    struct GlFunctions
    {
        
        using GenFramebuffers = void(APIENTRY*)(GLsizei, GLuint*);
        using DeleteFramebuffers = void(APIENTRY*)(GLsizei, const GLuint*);
        using BindFramebuffer = void(APIENTRY*)(GLenum, GLuint);
        using FramebufferTexture2D = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
        using CheckFramebufferStatus = GLenum(APIENTRY*)(GLenum);
        using GenRenderbuffers = void(APIENTRY*)(GLsizei, GLuint*);
        using DeleteRenderbuffers = void(APIENTRY*)(GLsizei, const GLuint*);
        using BindRenderbuffer = void(APIENTRY*)(GLenum, GLuint);
        using RenderbufferStorage = void(APIENTRY*)(GLenum, GLenum, GLsizei, GLsizei);
        using FramebufferRenderbuffer = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint);
        using GenQueries = void(APIENTRY*)(GLsizei, GLuint*);
        using DeleteQueries = void(APIENTRY*)(GLsizei, const GLuint*);
        using BeginQuery = void(APIENTRY*)(GLenum, GLuint);
        using EndQuery = void(APIENTRY*)(GLenum);
        using GetQueryObjectuiv = void(APIENTRY*)(GLuint, GLenum, GLuint*);
        using UseProgram = void(APIENTRY*)(GLuint);
        using ActiveTexture = void(APIENTRY*)(GLenum);

        GenFramebuffers gen_framebuffers = nullptr;
        DeleteFramebuffers delete_framebuffers = nullptr;
        BindFramebuffer bind_framebuffer = nullptr;
        FramebufferTexture2D framebuffer_texture_2d = nullptr;
        CheckFramebufferStatus check_framebuffer_status = nullptr;
        GenRenderbuffers gen_renderbuffers = nullptr;
        DeleteRenderbuffers delete_renderbuffers = nullptr;
        BindRenderbuffer bind_renderbuffer = nullptr;
        RenderbufferStorage renderbuffer_storage = nullptr;
        FramebufferRenderbuffer framebuffer_renderbuffer = nullptr;
        GenQueries gen_queries = nullptr;
        DeleteQueries delete_queries = nullptr;
        BeginQuery begin_query = nullptr;
        EndQuery end_query = nullptr;
        GetQueryObjectuiv get_query_object_uiv = nullptr;
        UseProgram use_program = nullptr;
        ActiveTexture active_texture = nullptr;
    };

    struct EyeSwapchain
    {

        XrSwapchain handle = XR_NULL_HANDLE;
        int width = 0;
        int height = 0;
        uint32_t acquired_image_index = 0;
        uint32_t last_released_image_index = 0;
        std::vector<XrSwapchainImageOpenGLKHR> images;
    };

    XrInstance g_instance = XR_NULL_HANDLE;
    XrSystemId g_system = XR_NULL_SYSTEM_ID;
    XrSession g_session = XR_NULL_HANDLE;
    XrSpace g_space = XR_NULL_HANDLE;
    XrSpace g_view_space = XR_NULL_HANDLE;

    bool g_head_pose_valid = false;
    float g_head_position[3] = {0.0f, 0.0f, 0.0f};
    float g_head_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool g_session_running = false;

    XrSessionState g_session_state = XR_SESSION_STATE_UNKNOWN;
    XrEnvironmentBlendMode g_blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    XrEnvironmentBlendMode g_default_blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;

    bool g_alpha_blend_available = false;
    bool g_alpha_blend_enabled = false;

    std::array<EyeSwapchain, 2> g_eyes;
    std::array<GLuint, 2> g_controller_depth_buffers = {};
    std::array<XrViewConfigurationView, 2> g_view_configs;
    GlFunctions g_gl;
    GLuint g_framebuffer = 0;
    bool g_controller_depth_ready = false;
    int64_t g_color_format = 0;

    EyeSwapchain g_panel;
    EyeSwapchain g_keyboard;
    GLuint g_panel_projection_texture = 0;
    GLuint g_keyboard_projection_texture = 0;
    int g_panel_projection_texture_width = 0;
    int g_panel_projection_texture_height = 0;
    int g_keyboard_projection_texture_width = 0;
    int g_keyboard_projection_texture_height = 0;
    bool g_panel_projection_texture_valid = false;
    bool g_keyboard_projection_texture_valid = false;
    GLuint g_steamvr_background_texture = 0;
    int g_steamvr_background_width = 0;
    int g_steamvr_background_height = 0;
    bool g_steamvr_background_load_attempted = false;

    bool g_panel_acquired = false;
    bool g_panel_has_image = false;
    bool g_panel_visible = false;
    bool g_panel_texture_dimensions_logged = false;
    bool g_keyboard_acquired = false;
    bool g_keyboard_has_image = false;
    bool g_keyboard_visible = false;
    bool g_keyboard_texture_dimensions_logged = false;

    XrPosef g_panel_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.5f}};
    XrExtent2Df g_panel_size = {1.70f, 1.0625f};
    XrPosef g_keyboard_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, -0.25f, -1.42f}};
    XrExtent2Df g_keyboard_size = {1.70f, 0.6375f};
    bool g_manual_control_scene_active = false;
    bool g_manual_cylinder_visible = false;
    XrPosef g_manual_cylinder_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    GLint g_keyboard_prev_read_fb = 0;
    GLint g_keyboard_prev_draw_fb = 0;
    GLint g_keyboard_prev_viewport[4] = {0, 0, 0, 0};
    bool g_keyboard_prev_scissor = false;
    bool g_keyboard_prev_srgb = false;
    GLint g_panel_prev_read_fb = 0;
    GLint g_panel_prev_draw_fb = 0;
    GLint g_panel_prev_viewport[4] = {0, 0, 0, 0};

    bool g_panel_prev_scissor = false;
    bool g_panel_prev_srgb = false;

    std::string g_status = "OpenXR not initialized";

    float g_video_view_yaw = 0.0f;
    float g_video_view_pitch = 0.0f;
    float g_video_view_fov = 90.0f;
    float g_image_zoom_scale = 1.0f;
    float g_flat_perspective_world_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    bool g_flat_perspective_world_locked = false;
    float g_image_world_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool g_image_world_orientation_locked = false;
    float g_image_world_position[3] = {};
    bool g_image_world_position_locked = false;

    constexpr const char* kValveFrameInteractionExtension = "XR_VALVE_frame_controller_interaction";

    XrActionSet g_controller_action_set = XR_NULL_HANDLE;
    XrAction g_aim_action = XR_NULL_HANDLE;
    XrAction g_grip_pose_action = XR_NULL_HANDLE;
    XrAction g_trigger_action = XR_NULL_HANDLE;
    XrAction g_trigger_touch_action = XR_NULL_HANDLE;
    XrAction g_select_action = XR_NULL_HANDLE;
    XrAction g_thumbstick_x_action = XR_NULL_HANDLE;
    XrAction g_thumbstick_y_action = XR_NULL_HANDLE;
    XrAction g_thumbstick_click_action = XR_NULL_HANDLE;
    XrAction g_toggle_left_action = XR_NULL_HANDLE;
    XrAction g_toggle_right_action = XR_NULL_HANDLE;
    XrAction g_pause_action = XR_NULL_HANDLE;
    XrAction g_manual_toggle_action = XR_NULL_HANDLE;
    XrAction g_grip_action = XR_NULL_HANDLE;

    std::array<XrPath, 2> g_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
    std::array<XrSpace, 2> g_aim_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    std::array<XrSpace, 2> g_grip_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    std::array<XrPath, 2> g_last_interaction_profiles = {XR_NULL_PATH, XR_NULL_PATH};
    VrSessionInputState g_controller_input = {};

    bool g_controller_actions_ready = false;
    bool g_controller_actions_synced = false;
    int g_manual_control_hand = -1;
    bool g_frame_profile_enabled = false;
    bool g_generic_controller_enabled = false;
    bool g_previous_toggle_left = false;
    bool g_previous_toggle_right = false;
    bool g_previous_pause = false;
    std::array<bool, 2> g_previous_trigger_down = {false, false};
    std::array<bool, 2> g_previous_grip_down = {false, false};
    std::array<bool, 2> g_previous_thumbstick_click = {false, false};
    bool g_panel_toggle_pending = false;
    bool g_pause_pending = false;
    bool g_zoom_reset_pending = false;

    std::chrono::steady_clock::time_point g_last_input_log = {};
    std::array<std::chrono::steady_clock::time_point, 2> g_last_pointer_contact = {};
    std::array<bool, 2> g_last_pointer_ray_active = {false, false};

    constexpr size_t kGpuTimingSlotCount = 8;
    struct TimingStats
    {

        double total_ms = 0.0;
        double max_ms = 0.0;

        uint64_t samples = 0;
        uint64_t skipped = 0;

        void add(double milliseconds)
        {

            total_ms += milliseconds;
            max_ms = std::max(max_ms, milliseconds);
            ++samples;
        }

        void reset()
        {

            total_ms = 0.0;
            max_ms = 0.0;
            samples = 0;
            skipped = 0;
        }

        double average_ms() const
        {

            return samples ? total_ms / static_cast<double>(samples) : 0.0;
        }
    };

    std::array<std::array<GLuint, kGpuTimingSlotCount>, 2> g_eye_gpu_queries = {};
    std::array<std::array<bool, kGpuTimingSlotCount>, 2> g_eye_gpu_query_pending = {};
    std::array<TimingStats, 2> g_eye_gpu_stats = {};
    std::array<TimingStats, 2> g_eye_cpu_stats = {};

    TimingStats g_xr_wait_cpu_stats;
    TimingStats g_xr_end_cpu_stats;

    bool g_gpu_timing_supported = false;

    size_t g_gpu_timing_cursor = 0;
    std::chrono::steady_clock::time_point g_timing_report_start = {};

    void set_status(const std::string& value)
    {

        g_status = value;
        app_log("openxr", "%s", g_status.c_str());
    }

    bool xr_ok(XrResult result, const char* operation)
    {

        if (XR_SUCCEEDED(result))
        {

            return true;
        }

        char result_text[XR_MAX_RESULT_STRING_SIZE] = {};
        
        if (g_instance != XR_NULL_HANDLE)
        {

            xrResultToString(g_instance, result, result_text);
        }

        if (result_text[0] == '\0')
        {

            std::snprintf(result_text, sizeof(result_text), "XrResult %d", static_cast<int>(result));
        }

        set_status(std::string(operation) + " failed: " + result_text);

        return false;
    }

    template<typename T>
    T load_gl_function(const char* name)
    {

        return reinterpret_cast<T>(glfwGetProcAddress(name));
    }

    bool load_gl_functions(void)
    {

        g_gl.gen_framebuffers = load_gl_function<GlFunctions::GenFramebuffers>("glGenFramebuffers");
        g_gl.delete_framebuffers = load_gl_function<GlFunctions::DeleteFramebuffers>("glDeleteFramebuffers");
        g_gl.bind_framebuffer = load_gl_function<GlFunctions::BindFramebuffer>("glBindFramebuffer");
        g_gl.framebuffer_texture_2d = load_gl_function<GlFunctions::FramebufferTexture2D>("glFramebufferTexture2D");
        g_gl.check_framebuffer_status = load_gl_function<GlFunctions::CheckFramebufferStatus>("glCheckFramebufferStatus");
        g_gl.gen_renderbuffers = load_gl_function<GlFunctions::GenRenderbuffers>("glGenRenderbuffers");
        g_gl.delete_renderbuffers = load_gl_function<GlFunctions::DeleteRenderbuffers>("glDeleteRenderbuffers");
        g_gl.bind_renderbuffer = load_gl_function<GlFunctions::BindRenderbuffer>("glBindRenderbuffer");
        g_gl.renderbuffer_storage = load_gl_function<GlFunctions::RenderbufferStorage>("glRenderbufferStorage");
        g_gl.framebuffer_renderbuffer = load_gl_function<GlFunctions::FramebufferRenderbuffer>("glFramebufferRenderbuffer");
        g_gl.use_program = load_gl_function<GlFunctions::UseProgram>("glUseProgram");
        g_gl.active_texture = load_gl_function<GlFunctions::ActiveTexture>("glActiveTexture");
        return g_gl.gen_framebuffers && g_gl.delete_framebuffers && g_gl.bind_framebuffer &&
            g_gl.framebuffer_texture_2d && g_gl.check_framebuffer_status && g_gl.use_program;
    }

    bool initialize_gpu_timing(void)
    {

        if (!glfwExtensionSupported("GL_ARB_timer_query"))
        {

            app_log("openxr", "Per-eye GPU timing unavailable (GL_ARB_timer_query not supported); CPU timings remain enabled");

            return false;
        }

        g_gl.gen_queries = load_gl_function<GlFunctions::GenQueries>("glGenQueries");
        g_gl.delete_queries = load_gl_function<GlFunctions::DeleteQueries>("glDeleteQueries");
        g_gl.begin_query = load_gl_function<GlFunctions::BeginQuery>("glBeginQuery");
        g_gl.end_query = load_gl_function<GlFunctions::EndQuery>("glEndQuery");
        g_gl.get_query_object_uiv = load_gl_function<GlFunctions::GetQueryObjectuiv>("glGetQueryObjectuiv");

        if (!g_gl.gen_queries || !g_gl.delete_queries || !g_gl.begin_query ||
            !g_gl.end_query || !g_gl.get_query_object_uiv)
        {

            app_log("openxr", "Per-eye GPU timing unavailable (timer-query entry points missing); CPU timings remain enabled");

            return false;
        }

        std::array<GLuint, 2 * kGpuTimingSlotCount> queries = {};
        g_gl.gen_queries(static_cast<GLsizei>(queries.size()), queries.data());
        if (std::any_of(queries.begin(), queries.end(), [](GLuint query) { return query == 0; }))
        {

            g_gl.delete_queries(static_cast<GLsizei>(queries.size()), queries.data());

            g_gl.gen_queries = nullptr;
            g_gl.delete_queries = nullptr;
            g_gl.begin_query = nullptr;
            g_gl.end_query = nullptr;
            g_gl.get_query_object_uiv = nullptr;

            app_log("openxr", "Per-eye GPU timing unavailable (could not allocate timer queries); CPU timings remain enabled");
            return false;
        }

        for (size_t eye = 0; eye < 2; ++eye)
        {

            for (size_t slot = 0; slot < kGpuTimingSlotCount; ++slot)
            {

                g_eye_gpu_queries[eye][slot] = queries[eye * kGpuTimingSlotCount + slot];
            }
        }

        g_gpu_timing_supported = true;
        g_timing_report_start = std::chrono::steady_clock::now();
        app_log("openxr", "Per-eye GPU timing enabled (8-slot non-blocking timer-query ring)");

        return true;
    }

    void collect_gpu_timing_results(void)
    {

        if (!g_gpu_timing_supported)
        {

            return;
        }

        for (size_t eye = 0; eye < 2; ++eye)
        {

            for (size_t slot = 0; slot < kGpuTimingSlotCount; ++slot)
            {

                if (!g_eye_gpu_query_pending[eye][slot])
                {

                    continue;
                }

                const GLuint query = g_eye_gpu_queries[eye][slot];
                GLuint available = 0;
                g_gl.get_query_object_uiv(query, GL_QUERY_RESULT_AVAILABLE, &available);
                if (!available)
                {

                    continue;
                }

                GLuint elapsed_nanoseconds = 0;

                g_gl.get_query_object_uiv(query, GL_QUERY_RESULT, &elapsed_nanoseconds);
                g_eye_gpu_stats[eye].add(static_cast<double>(elapsed_nanoseconds) / 1000000.0);
                g_eye_gpu_query_pending[eye][slot] = false;
            }
        }
    }

    bool begin_eye_gpu_timing(uint32_t eye_index)
    {

        if (!g_gpu_timing_supported)
        {

            return false;
        }

        if (g_eye_gpu_query_pending[eye_index][g_gpu_timing_cursor])
        {

            ++g_eye_gpu_stats[eye_index].skipped;
            return false;
        }

        g_gl.begin_query(GL_TIME_ELAPSED, g_eye_gpu_queries[eye_index][g_gpu_timing_cursor]);
        return true;
    }

    void end_eye_gpu_timing(uint32_t eye_index, bool started)
    {

        if (started)
        {

            g_gl.end_query(GL_TIME_ELAPSED);
            g_eye_gpu_query_pending[eye_index][g_gpu_timing_cursor] = true;
        }
    }

    void report_frame_timing(void)
    {

        const auto now = std::chrono::steady_clock::now();

        if (g_timing_report_start.time_since_epoch().count() == 0)
        {

            g_timing_report_start = now;
            return;
        }
        if (now - g_timing_report_start < std::chrono::seconds(5))
        {

            return;
        }

        const TimingStats& left_cpu = g_eye_cpu_stats[0];
        const TimingStats& right_cpu = g_eye_cpu_stats[1];

        if (g_gpu_timing_supported)
        {

            const TimingStats& left_gpu = g_eye_gpu_stats[0];
            const TimingStats& right_gpu = g_eye_gpu_stats[1];
            app_log("openxr",
                    "frame timing (5s): waitCPU avg=%.2f max=%.2fms | left CPU avg=%.2f max=%.2fms GPU avg=%.2f max=%.2fms n=%llu skipped=%llu | right CPU avg=%.2f max=%.2fms GPU avg=%.2f max=%.2fms n=%llu skipped=%llu | endCPU avg=%.2f max=%.2fms",
                    g_xr_wait_cpu_stats.average_ms(), g_xr_wait_cpu_stats.max_ms,
                    left_cpu.average_ms(), left_cpu.max_ms,
                    left_gpu.average_ms(), left_gpu.max_ms,
                    static_cast<unsigned long long>(left_gpu.samples),
                    static_cast<unsigned long long>(left_gpu.skipped),
                    right_cpu.average_ms(), right_cpu.max_ms,
                    right_gpu.average_ms(), right_gpu.max_ms,
                    static_cast<unsigned long long>(right_gpu.samples),
                    static_cast<unsigned long long>(right_gpu.skipped),
                    g_xr_end_cpu_stats.average_ms(), g_xr_end_cpu_stats.max_ms);
        }
        else
        {

            app_log("openxr",
                    "frame timing (5s, CPU only): wait avg=%.2f max=%.2fms | left eye avg=%.2f max=%.2fms | right eye avg=%.2f max=%.2fms | end avg=%.2f max=%.2fms",
                    g_xr_wait_cpu_stats.average_ms(), g_xr_wait_cpu_stats.max_ms,
                    left_cpu.average_ms(), left_cpu.max_ms,
                    right_cpu.average_ms(), right_cpu.max_ms,
                    g_xr_end_cpu_stats.average_ms(), g_xr_end_cpu_stats.max_ms);
        }

        g_xr_wait_cpu_stats.reset();
        g_xr_end_cpu_stats.reset();
        g_eye_cpu_stats[0].reset();
        g_eye_cpu_stats[1].reset();
        g_eye_gpu_stats[0].reset();
        g_eye_gpu_stats[1].reset();
        g_timing_report_start = now;
    }

    void reset_frame_timing_window(void)
    {

        g_xr_wait_cpu_stats.reset();
        g_xr_end_cpu_stats.reset();
        g_eye_cpu_stats[0].reset();
        g_eye_cpu_stats[1].reset();
        g_eye_gpu_stats[0].reset();
        g_eye_gpu_stats[1].reset();
        g_timing_report_start = std::chrono::steady_clock::now();
    }

    void destroy_gpu_timing(void)
    {

        if (g_gpu_timing_supported && g_gl.delete_queries)
        {

            std::array<GLuint, 2 * kGpuTimingSlotCount> queries = {};
            for (size_t eye = 0; eye < 2; ++eye)
            {

                for (size_t slot = 0; slot < kGpuTimingSlotCount; ++slot)
                {

                    queries[eye * kGpuTimingSlotCount + slot] = g_eye_gpu_queries[eye][slot];
                }
            }
            g_gl.delete_queries(static_cast<GLsizei>(queries.size()), queries.data());
        }

        g_eye_gpu_queries = {};
        g_eye_gpu_query_pending = {};
        g_eye_gpu_stats = {};
        g_eye_cpu_stats = {};
        g_xr_wait_cpu_stats.reset();
        g_xr_end_cpu_stats.reset();
        g_gpu_timing_supported = false;
        g_gpu_timing_cursor = 0;
        g_timing_report_start = {};
    }

    void destroy_resources(void)
    {

        vr_controller_models_shutdown();
        destroy_gpu_timing();
        const GLuint projection_textures[] = {
            g_panel_projection_texture,
            g_keyboard_projection_texture,
            g_steamvr_background_texture
        };
        glDeleteTextures(3, projection_textures);
        g_panel_projection_texture = 0;
        g_keyboard_projection_texture = 0;
        g_panel_projection_texture_width = 0;
        g_panel_projection_texture_height = 0;
        g_keyboard_projection_texture_width = 0;
        g_keyboard_projection_texture_height = 0;
        g_steamvr_background_texture = 0;
        g_steamvr_background_width = 0;
        g_steamvr_background_height = 0;
        g_steamvr_background_load_attempted = false;
        g_panel_projection_texture_valid = false;
        g_keyboard_projection_texture_valid = false;
        if (g_gl.delete_renderbuffers)
        {
            g_gl.delete_renderbuffers(static_cast<GLsizei>(g_controller_depth_buffers.size()),
                                      g_controller_depth_buffers.data());
        }
        g_controller_depth_buffers = {};
        g_controller_depth_ready = false;
        if (g_framebuffer && g_gl.delete_framebuffers)
        {

            g_gl.delete_framebuffers(1, &g_framebuffer);
        }

        g_framebuffer = 0;

        for (EyeSwapchain& eye : g_eyes)
        {

            if (eye.handle != XR_NULL_HANDLE)
            {

                xrDestroySwapchain(eye.handle);
                eye.handle = XR_NULL_HANDLE;
            }
            eye.images.clear();
            eye.width = 0;
            eye.height = 0;
        }

        if (g_panel.handle != XR_NULL_HANDLE)
        {

            xrDestroySwapchain(g_panel.handle);
        }
        if (g_keyboard.handle != XR_NULL_HANDLE)
        {

            xrDestroySwapchain(g_keyboard.handle);
        }
        g_panel = EyeSwapchain();
        g_keyboard = EyeSwapchain();
        g_panel_acquired = false;
        g_panel_has_image = false;
        g_panel_visible = false;
        g_panel_texture_dimensions_logged = false;
        g_keyboard_acquired = false;
        g_keyboard_has_image = false;
        g_keyboard_visible = false;
        g_keyboard_texture_dimensions_logged = false;
        g_manual_control_scene_active = false;
        g_manual_cylinder_visible = false;
        g_manual_cylinder_pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
        g_color_format = 0;

        for (XrSpace& aim_space : g_aim_spaces)
        {

            if (aim_space != XR_NULL_HANDLE)
            {

                xrDestroySpace(aim_space);
                aim_space = XR_NULL_HANDLE;
            }
        }
        for (XrSpace& grip_space : g_grip_spaces)
        {

            if (grip_space != XR_NULL_HANDLE)
            {

                xrDestroySpace(grip_space);
                grip_space = XR_NULL_HANDLE;
            }
        }
        if (g_controller_action_set != XR_NULL_HANDLE)
        {

            xrDestroyActionSet(g_controller_action_set);
            g_controller_action_set = XR_NULL_HANDLE;
        }

        g_aim_action = XR_NULL_HANDLE;
        g_grip_pose_action = XR_NULL_HANDLE;
        g_trigger_action = XR_NULL_HANDLE;
        g_trigger_touch_action = XR_NULL_HANDLE;
        g_select_action = XR_NULL_HANDLE;
        g_thumbstick_x_action = XR_NULL_HANDLE;
        g_thumbstick_y_action = XR_NULL_HANDLE;
        g_thumbstick_click_action = XR_NULL_HANDLE;
        g_toggle_left_action = XR_NULL_HANDLE;
        g_toggle_right_action = XR_NULL_HANDLE;
        g_pause_action = XR_NULL_HANDLE;
        g_manual_toggle_action = XR_NULL_HANDLE;
        g_grip_action = XR_NULL_HANDLE;
        g_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
        g_aim_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        g_grip_spaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        g_last_interaction_profiles = {XR_NULL_PATH, XR_NULL_PATH};
        g_controller_input = {};
        g_last_pointer_contact = {};
        g_last_pointer_ray_active = {false, false};
        g_previous_trigger_down = {false, false};
        g_previous_grip_down = {false, false};
        g_previous_thumbstick_click = {false, false};
        g_zoom_reset_pending = false;
        g_controller_actions_ready = false;
        g_controller_actions_synced = false;
        g_manual_control_hand = -1;
        g_frame_profile_enabled = false;
        g_generic_controller_enabled = false;
        g_previous_toggle_left = false;
        g_previous_toggle_right = false;
        g_previous_pause = false;
        g_panel_toggle_pending = false;
        g_pause_pending = false;
        g_last_input_log = {};

        if (g_view_space != XR_NULL_HANDLE)
        {

            xrDestroySpace(g_view_space);
            g_view_space = XR_NULL_HANDLE;
        }

        g_head_pose_valid = false;
        g_head_position[0] = g_head_position[1] = g_head_position[2] = 0.0f;
        g_head_orientation[0] = g_head_orientation[1] = g_head_orientation[2] = 0.0f;
        g_head_orientation[3] = 1.0f;
        g_image_world_orientation_locked = false;
        g_image_world_position_locked = false;

        if (g_space != XR_NULL_HANDLE)
        {

            xrDestroySpace(g_space);
            g_space = XR_NULL_HANDLE;
        }

        if (g_session != XR_NULL_HANDLE)
        {

            xrDestroySession(g_session);
            g_session = XR_NULL_HANDLE;
        }

        if (g_instance != XR_NULL_HANDLE)
        {

            xrDestroyInstance(g_instance);
            g_instance = XR_NULL_HANDLE;
        }

        g_system = XR_NULL_SYSTEM_ID;
        g_session_running = false;
        g_session_state = XR_SESSION_STATE_UNKNOWN;
        g_blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        g_default_blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        g_alpha_blend_available = false;
        g_alpha_blend_enabled = false;
        g_gl = {};
    }

    bool has_extension(const std::vector<XrExtensionProperties>& extensions, const char* name)
    {

        return std::any_of(extensions.begin(), extensions.end(), [name](const XrExtensionProperties& ext)
        {

            return std::strcmp(ext.extensionName, name) == 0;
        });
    }

    bool string_to_path(const char* value, XrPath* path)
    {

        return value && path && xr_ok(xrStringToPath(g_instance, value, path), "xrStringToPath");
    }

    bool create_action(const char* name, const char* localized_name, XrActionType type,
                    const XrPath* subaction_paths, uint32_t subaction_count, XrAction* action)
    {

        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        std::snprintf(info.actionName, sizeof(info.actionName), "%s", name);
        std::snprintf(info.localizedActionName, sizeof(info.localizedActionName), "%s", localized_name);
        info.actionType = type;
        info.countSubactionPaths = subaction_count;
        info.subactionPaths = subaction_paths;

        return xr_ok(xrCreateAction(g_controller_action_set, &info, action), name);
    }

    void add_binding(std::vector<XrActionSuggestedBinding>& bindings, XrAction action,
                    const char* path_text)
    {

        XrPath path = XR_NULL_PATH;

        if (string_to_path(path_text, &path))
        {

            bindings.push_back({action, path});
        }
    }

    void suggest_bindings(const char* profile_path_text,
                        const std::vector<XrActionSuggestedBinding>& bindings,
                        const char* label)
    {

        XrPath profile_path = XR_NULL_PATH;

        if (bindings.empty() || !string_to_path(profile_path_text, &profile_path))
        {

            app_log("openxr", "Controller bindings skipped for %s (profile path unavailable)", label);
            return;
        }

        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profile_path;
        suggested.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
        suggested.suggestedBindings = bindings.data();
        const XrResult result = xrSuggestInteractionProfileBindings(g_instance, &suggested);
        if (XR_SUCCEEDED(result))
        {

            app_log("openxr", "Controller bindings suggested for %s (%u bindings)",
                    label, suggested.countSuggestedBindings);
        }
        else
        {

            char result_text[XR_MAX_RESULT_STRING_SIZE] = {};
            xrResultToString(g_instance, result, result_text);
            app_log("openxr", "Controller bindings not accepted for %s: %s", label,
                    result_text[0] ? result_text : "OpenXR binding error");
        }
    }

    void suggest_controller_bindings(void)
    {

        if (g_frame_profile_enabled)
        {

            std::vector<XrActionSuggestedBinding> frame;
            add_binding(frame, g_aim_action, "/user/hand/left/input/aim/pose");
            add_binding(frame, g_aim_action, "/user/hand/right/input/aim/pose");
            add_binding(frame, g_grip_pose_action, "/user/hand/left/input/grip/pose");
            add_binding(frame, g_grip_pose_action, "/user/hand/right/input/grip/pose");
            add_binding(frame, g_trigger_action, "/user/hand/left/input/trigger/value");
            add_binding(frame, g_trigger_action, "/user/hand/right/input/trigger/value");
            add_binding(frame, g_trigger_touch_action, "/user/hand/left/input/trigger/touch");
            add_binding(frame, g_trigger_touch_action, "/user/hand/right/input/trigger/touch");
            add_binding(frame, g_select_action, "/user/hand/left/input/trigger/click");
            add_binding(frame, g_select_action, "/user/hand/right/input/trigger/click");
            add_binding(frame, g_thumbstick_x_action, "/user/hand/left/input/thumbstick/x");
            add_binding(frame, g_thumbstick_x_action, "/user/hand/right/input/thumbstick/x");
            add_binding(frame, g_thumbstick_y_action, "/user/hand/left/input/thumbstick/y");
            add_binding(frame, g_thumbstick_y_action, "/user/hand/right/input/thumbstick/y");
            add_binding(frame, g_thumbstick_click_action, "/user/hand/left/input/thumbstick/click");
            add_binding(frame, g_thumbstick_click_action, "/user/hand/right/input/thumbstick/click");
            add_binding(frame, g_toggle_left_action, "/user/hand/left/input/dpad_right/click");
            add_binding(frame, g_toggle_right_action, "/user/hand/right/input/b/click");
            add_binding(frame, g_pause_action, "/user/hand/left/input/dpad_down/click");
            add_binding(frame, g_manual_toggle_action, "/user/hand/left/input/dpad_left/click");
            add_binding(frame, g_manual_toggle_action, "/user/hand/right/input/x/click");
            add_binding(frame, g_grip_action, "/user/hand/left/input/squeeze/value");
            add_binding(frame, g_grip_action, "/user/hand/right/input/squeeze/value");
            suggest_bindings("/interaction_profiles/valve/frame_controller_valve", frame, "Steam Frame");
        }

        std::vector<XrActionSuggestedBinding> index;
        add_binding(index, g_aim_action, "/user/hand/left/input/aim/pose");
        add_binding(index, g_aim_action, "/user/hand/right/input/aim/pose");
        add_binding(index, g_grip_pose_action, "/user/hand/left/input/grip/pose");
        add_binding(index, g_grip_pose_action, "/user/hand/right/input/grip/pose");
        add_binding(index, g_trigger_action, "/user/hand/left/input/trigger/value");
        add_binding(index, g_trigger_action, "/user/hand/right/input/trigger/value");
        add_binding(index, g_trigger_touch_action, "/user/hand/left/input/trigger/touch");
        add_binding(index, g_trigger_touch_action, "/user/hand/right/input/trigger/touch");
        add_binding(index, g_select_action, "/user/hand/left/input/trigger/click");
        add_binding(index, g_select_action, "/user/hand/right/input/trigger/click");
        add_binding(index, g_thumbstick_x_action, "/user/hand/left/input/thumbstick/x");
        add_binding(index, g_thumbstick_x_action, "/user/hand/right/input/thumbstick/x");
        add_binding(index, g_thumbstick_y_action, "/user/hand/left/input/thumbstick/y");
        add_binding(index, g_thumbstick_y_action, "/user/hand/right/input/thumbstick/y");
        add_binding(index, g_thumbstick_click_action, "/user/hand/left/input/thumbstick/click");
        add_binding(index, g_thumbstick_click_action, "/user/hand/right/input/thumbstick/click");
        add_binding(index, g_grip_action, "/user/hand/left/input/squeeze/value");
        add_binding(index, g_grip_action, "/user/hand/right/input/squeeze/value");
        suggest_bindings("/interaction_profiles/valve/index_controller", index, "Valve Index Controller");

        std::vector<XrActionSuggestedBinding> oculus;
        add_binding(oculus, g_aim_action, "/user/hand/left/input/aim/pose");
        add_binding(oculus, g_aim_action, "/user/hand/right/input/aim/pose");
        add_binding(oculus, g_grip_pose_action, "/user/hand/left/input/grip/pose");
        add_binding(oculus, g_grip_pose_action, "/user/hand/right/input/grip/pose");
        add_binding(oculus, g_trigger_action, "/user/hand/left/input/trigger/value");
        add_binding(oculus, g_trigger_action, "/user/hand/right/input/trigger/value");
        add_binding(oculus, g_select_action, "/user/hand/left/input/trigger/click");
        add_binding(oculus, g_select_action, "/user/hand/right/input/trigger/click");
        add_binding(oculus, g_thumbstick_x_action, "/user/hand/left/input/thumbstick/x");
        add_binding(oculus, g_thumbstick_x_action, "/user/hand/right/input/thumbstick/x");
        add_binding(oculus, g_thumbstick_y_action, "/user/hand/left/input/thumbstick/y");
        add_binding(oculus, g_thumbstick_y_action, "/user/hand/right/input/thumbstick/y");
        add_binding(oculus, g_thumbstick_click_action, "/user/hand/left/input/thumbstick/click");
        add_binding(oculus, g_thumbstick_click_action, "/user/hand/right/input/thumbstick/click");
        add_binding(oculus, g_toggle_left_action, "/user/hand/left/input/y/click");
        add_binding(oculus, g_toggle_right_action, "/user/hand/right/input/b/click");
        add_binding(oculus, g_pause_action, "/user/hand/left/input/menu/click");
        add_binding(oculus, g_manual_toggle_action, "/user/hand/left/input/x/click");
        add_binding(oculus, g_manual_toggle_action, "/user/hand/right/input/a/click");
        add_binding(oculus, g_grip_action, "/user/hand/left/input/squeeze/value");
        add_binding(oculus, g_grip_action, "/user/hand/right/input/squeeze/value");
        suggest_bindings("/interaction_profiles/oculus/touch_controller", oculus, "Oculus Touch compatibility");

        if (g_generic_controller_enabled)
        {

            std::vector<XrActionSuggestedBinding> generic;
            add_binding(generic, g_aim_action, "/user/hand/left/input/aim/pose");
            add_binding(generic, g_aim_action, "/user/hand/right/input/aim/pose");
            add_binding(generic, g_grip_pose_action, "/user/hand/left/input/grip/pose");
            add_binding(generic, g_grip_pose_action, "/user/hand/right/input/grip/pose");
            add_binding(generic, g_trigger_action, "/user/hand/left/input/trigger/value");
            add_binding(generic, g_trigger_action, "/user/hand/right/input/trigger/value");
            add_binding(generic, g_thumbstick_x_action, "/user/hand/left/input/thumbstick/x");
            add_binding(generic, g_thumbstick_x_action, "/user/hand/right/input/thumbstick/x");
            add_binding(generic, g_thumbstick_y_action, "/user/hand/left/input/thumbstick/y");
            add_binding(generic, g_thumbstick_y_action, "/user/hand/right/input/thumbstick/y");
            add_binding(generic, g_thumbstick_click_action, "/user/hand/left/input/thumbstick/click");
            add_binding(generic, g_thumbstick_click_action, "/user/hand/right/input/thumbstick/click");
            add_binding(generic, g_toggle_left_action, "/user/hand/left/input/secondary/click");
            add_binding(generic, g_toggle_right_action, "/user/hand/right/input/secondary/click");
            add_binding(generic, g_manual_toggle_action, "/user/hand/left/input/primary/click");
            add_binding(generic, g_manual_toggle_action, "/user/hand/right/input/primary/click");
            add_binding(generic, g_grip_action, "/user/hand/left/input/squeeze/value");
            add_binding(generic, g_grip_action, "/user/hand/right/input/squeeze/value");
            suggest_bindings("/interaction_profiles/khr/generic_controller", generic, "Khronos Generic Controller");
        }

        std::vector<XrActionSuggestedBinding> simple;
        add_binding(simple, g_aim_action, "/user/hand/left/input/aim/pose");
        add_binding(simple, g_aim_action, "/user/hand/right/input/aim/pose");
        add_binding(simple, g_select_action, "/user/hand/left/input/select/click");
        add_binding(simple, g_select_action, "/user/hand/right/input/select/click");
        suggest_bindings("/interaction_profiles/khr/simple_controller", simple, "KHR simple controller");
    }

    bool create_controller_actions(void)
    {

        XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::snprintf(set_info.actionSetName, sizeof(set_info.actionSetName), "tri_player_vr_ui");
        std::snprintf(set_info.localizedActionSetName, sizeof(set_info.localizedActionSetName), "Tri_Player VR UI");
        set_info.priority = 0;
        if (!xr_ok(xrCreateActionSet(g_instance, &set_info, &g_controller_action_set),
                "xrCreateActionSet(VR UI)"))
        {

            return false;
        }

        if (!string_to_path("/user/hand/left", &g_hand_paths[0]) ||
            !string_to_path("/user/hand/right", &g_hand_paths[1]))
        {

            return false;
        }

        const XrPath hand_paths[] = {g_hand_paths[0], g_hand_paths[1]};
        if (!create_action("aim_pose", "Controller Aim Pose", XR_ACTION_TYPE_POSE_INPUT,
                        hand_paths, 2, &g_aim_action) ||
            !create_action("grip_pose", "Controller Grip Pose", XR_ACTION_TYPE_POSE_INPUT,
                        hand_paths, 2, &g_grip_pose_action) ||
            !create_action("trigger_value", "Controller Trigger Value", XR_ACTION_TYPE_FLOAT_INPUT,
                        hand_paths, 2, &g_trigger_action) ||
            !create_action("trigger_touch", "Controller Trigger Touch", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_trigger_touch_action) ||
            !create_action("select_click", "Controller Select Click", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_select_action) ||
            !create_action("thumbstick_x", "Thumbstick Horizontal", XR_ACTION_TYPE_FLOAT_INPUT,
                        hand_paths, 2, &g_thumbstick_x_action) ||
            !create_action("thumbstick_y", "Thumbstick Vertical", XR_ACTION_TYPE_FLOAT_INPUT,
                        hand_paths, 2, &g_thumbstick_y_action) ||
            !create_action("thumbstick_click", "Reset VR Media Zoom", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_thumbstick_click_action) ||
            !create_action("toggle_left", "Toggle VR Panel Left", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_toggle_left_action) ||
            !create_action("toggle_right", "Toggle VR Panel Right", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_toggle_right_action) ||
            !create_action("toggle_pause_video", "Toggle Video Playback", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_pause_action) ||
            !create_action("manual_control_toggle", "Select Manual VR Control", XR_ACTION_TYPE_BOOLEAN_INPUT,
                        hand_paths, 2, &g_manual_toggle_action) ||
            !create_action("manual_control_grip", "Manual VR Control Grip", XR_ACTION_TYPE_FLOAT_INPUT,
                        hand_paths, 2, &g_grip_action))
        {

            return false;
        }

        for (size_t hand = 0; hand < 2; ++hand)
        {

            XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            space_info.action = g_aim_action;
            space_info.subactionPath = g_hand_paths[hand];
            space_info.poseInActionSpace.orientation.w = 1.0f;
            if (!xr_ok(xrCreateActionSpace(g_session, &space_info, &g_aim_spaces[hand]),
                    hand == 0 ? "xrCreateActionSpace(left aim)" : "xrCreateActionSpace(right aim)"))
            {

                return false;
            }

            space_info.action = g_grip_pose_action;
            if (!xr_ok(xrCreateActionSpace(g_session, &space_info, &g_grip_spaces[hand]),
                    hand == 0 ? "xrCreateActionSpace(left grip)" : "xrCreateActionSpace(right grip)"))
            {

                return false;
            }
        }

        suggest_controller_bindings();

        XrSessionActionSetsAttachInfo attach_info{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach_info.countActionSets = 1;
        attach_info.actionSets = &g_controller_action_set;
        if (!xr_ok(xrAttachSessionActionSets(g_session, &attach_info), "xrAttachSessionActionSets"))
        {

            return false;
        }

        g_controller_actions_ready = true;
        app_log("openxr", "Controller actions ready: aim and grip poses, trigger value/touch, thumbstick, buttons, squeeze grip, panel toggles, and playback pause");
        return true;
    }

    void log_interaction_profiles(void)
    {

        static const char* hand_names[] = {"left", "right"};
        for (size_t hand = 0; hand < 2; ++hand)
        {

            XrInteractionProfileState profile_state{XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_FAILED(xrGetCurrentInteractionProfile(g_session, g_hand_paths[hand], &profile_state)))
            {

                continue;
            }

            if (profile_state.interactionProfile == g_last_interaction_profiles[hand])
            {

                continue;
            }

            g_last_interaction_profiles[hand] = profile_state.interactionProfile;
            char profile_text[XR_MAX_PATH_LENGTH] = {};
            uint32_t path_length = 0;
            
            if (profile_state.interactionProfile != XR_NULL_PATH)
            {

                xrPathToString(g_instance, profile_state.interactionProfile,
                            static_cast<uint32_t>(sizeof(profile_text)), &path_length, profile_text);
            }

            app_log("openxr", "Interaction profile (%s): %s", hand_names[hand],
                    profile_text[0] ? profile_text : "none / not yet active");
        }
    }

    void get_boolean_action_state(XrAction action, XrPath subaction_path, bool* active, bool* value)
    {

        XrActionStateGetInfo get_info{XR_TYPE_ACTION_STATE_GET_INFO};
        get_info.action = action;
        get_info.subactionPath = subaction_path;
        XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
        
        if (XR_SUCCEEDED(xrGetActionStateBoolean(g_session, &get_info, &state)))
        {

            *active = state.isActive == XR_TRUE;
            *value = state.isActive && state.currentState;
        }
    }

    bool controller_pointer_active(const VrControllerInputState& input, size_t hand)
    {

        const auto now = std::chrono::steady_clock::now();
        const bool touch_contact = input.trigger_touch_active && input.trigger_touched;
        const bool trigger_pressed = input.trigger_down || input.trigger_value >= 0.05f;
        constexpr auto kPointerContactGrace = std::chrono::milliseconds(850);
        if (touch_contact || trigger_pressed)
        {
            g_last_pointer_contact[hand] = now;
        }
        const auto last_contact = g_last_pointer_contact[hand];
        const bool contact_recent = last_contact != std::chrono::steady_clock::time_point{} &&
            now - last_contact <= kPointerContactGrace;
        const bool pointer_active = touch_contact || trigger_pressed || contact_recent;
        if (pointer_active != g_last_pointer_ray_active[hand])
        {
            app_log("openxr", "Controller pointer ray %s (%s hand; touch=%d/%d trigger=%.2f click=%d grace=%ums)",
                    pointer_active ? "shown" : "hidden", hand == 0 ? "left" : "right",
                    input.trigger_touch_active ? 1 : 0, input.trigger_touched ? 1 : 0,
                    input.trigger_value, input.trigger_down ? 1 : 0,
                    static_cast<unsigned int>(kPointerContactGrace.count()));
            g_last_pointer_ray_active[hand] = pointer_active;
        }
        return pointer_active;
    }

    void get_float_action_state(XrAction action, XrPath subaction_path, bool* active, float* value)
    {

        XrActionStateGetInfo get_info{XR_TYPE_ACTION_STATE_GET_INFO};
        get_info.action = action;
        get_info.subactionPath = subaction_path;
        XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
        
        if (XR_SUCCEEDED(xrGetActionStateFloat(g_session, &get_info, &state)))
        {

            *active = state.isActive == XR_TRUE;
            *value = state.isActive ? state.currentState : 0.0f;
        }
    }

    void sample_controller_actions(XrTime predicted_display_time)
    {

        if (!g_controller_actions_ready)
        {

            return;
        }

        XrActiveActionSet active_set{};
        active_set.actionSet = g_controller_action_set;
        active_set.subactionPath = XR_NULL_PATH;
        XrActionsSyncInfo sync_info{XR_TYPE_ACTIONS_SYNC_INFO};
        sync_info.countActiveActionSets = 1;
        sync_info.activeActionSets = &active_set;
        const XrResult sync_result = xrSyncActions(g_session, &sync_info);
        
        if (XR_FAILED(sync_result))
        {

            g_controller_actions_synced = false;
            g_controller_input = {};
            g_last_pointer_contact = {};
            g_last_pointer_ray_active = {false, false};
            g_previous_trigger_down = {false, false};
            g_previous_grip_down = {false, false};
            g_previous_thumbstick_click = {false, false};
            g_zoom_reset_pending = false;
            g_previous_toggle_left = false;
            g_previous_toggle_right = false;
            g_previous_pause = false;

            return;
        }

        g_controller_actions_synced = true;
        log_interaction_profiles();
        VrSessionInputState next = {};
        bool left_toggle_active = false;
        bool right_toggle_active = false;
        get_boolean_action_state(g_toggle_left_action, g_hand_paths[0],
                                &left_toggle_active, &next.left_toggle_down);
        get_boolean_action_state(g_toggle_right_action, g_hand_paths[1],
                                &right_toggle_active, &next.right_toggle_down);
        (void)left_toggle_active;
        (void)right_toggle_active;

        bool manual_left_active = false;
        bool manual_right_active = false;
        get_boolean_action_state(g_manual_toggle_action, g_hand_paths[0],
                                 &manual_left_active, &next.left.manual_toggle_down);
        get_boolean_action_state(g_manual_toggle_action, g_hand_paths[1],
                                 &manual_right_active, &next.right.manual_toggle_down);
        (void)manual_left_active;
        (void)manual_right_active;
        const bool manual_selection_down =
            next.left.manual_toggle_down || next.right.manual_toggle_down;

        bool pause_left_active = false;
        bool pause_right_active = false;
        bool pause_left_down = false;
        bool pause_right_down = false;
        get_boolean_action_state(g_pause_action, g_hand_paths[0], &pause_left_active, &pause_left_down);
        get_boolean_action_state(g_pause_action, g_hand_paths[1], &pause_right_active, &pause_right_down);
        (void)pause_left_active;
        (void)pause_right_active;
        const bool pause_down = !manual_selection_down &&
            (pause_left_down || pause_right_down);
        if (manual_selection_down)
        {

            g_pause_pending = false;
            g_panel_toggle_pending = false;
        }
        else if (pause_down && !g_previous_pause)
        {

            g_pause_pending = true;
        }
        g_previous_pause = pause_down;

        const bool left_toggle_edge = !manual_selection_down &&
            next.left_toggle_down && !g_previous_toggle_left;
        const bool right_toggle_edge = !manual_selection_down &&
            next.right_toggle_down && !g_previous_toggle_right;
        
        if (left_toggle_edge || right_toggle_edge)
        {

            g_panel_toggle_pending = true;
        }

        g_previous_toggle_left = next.left_toggle_down;
        g_previous_toggle_right = next.right_toggle_down;

        VrControllerInputState* hands[] = {&next.left, &next.right};
        
        for (size_t hand = 0; hand < 2; ++hand)
        {

            VrControllerInputState& input = *hands[hand];
            bool grip_active = false;
            get_float_action_state(g_grip_action, g_hand_paths[hand], &grip_active, &input.grip_value);
            input.grip_value = std::clamp(input.grip_value, 0.0f, 1.0f);
            const float grip_threshold = g_previous_grip_down[hand] ? 0.45f : 0.65f;
            input.grip_down = grip_active && input.grip_value >= grip_threshold;
            g_previous_grip_down[hand] = input.grip_down;
            bool trigger_active = false;
            get_float_action_state(g_trigger_action, g_hand_paths[hand],
                                &trigger_active, &input.trigger_value);
            get_boolean_action_state(g_trigger_touch_action, g_hand_paths[hand],
                                     &input.trigger_touch_active, &input.trigger_touched);
            bool select_active = false;
            bool select_down = false;
            get_boolean_action_state(g_select_action, g_hand_paths[hand],
                                    &select_active, &select_down);
            input.trigger_value = std::clamp(input.trigger_value, 0.0f, 1.0f);
            constexpr float kTriggerPressThreshold = 0.35f;
            constexpr float kTriggerReleaseThreshold = 0.20f;
            const float trigger_threshold = g_previous_trigger_down[hand]
                ? kTriggerReleaseThreshold : kTriggerPressThreshold;
            input.trigger_down = (trigger_active &&
                                  input.trigger_value >= trigger_threshold) ||
                                 (select_active && select_down);
            g_previous_trigger_down[hand] = input.trigger_down;
            bool stick_x_active = false;
            get_float_action_state(g_thumbstick_x_action, g_hand_paths[hand],
                                &stick_x_active, &input.thumbstick_x);
            bool stick_y_active = false;
            get_float_action_state(g_thumbstick_y_action, g_hand_paths[hand],
                                &stick_y_active, &input.thumbstick_y);
            bool thumbstick_click_active = false;
            bool thumbstick_click_down = false;
            get_boolean_action_state(g_thumbstick_click_action, g_hand_paths[hand],
                                    &thumbstick_click_active, &thumbstick_click_down);
            if (thumbstick_click_down && !g_previous_thumbstick_click[hand])
            {

                g_zoom_reset_pending = true;
            }
            g_previous_thumbstick_click[hand] = thumbstick_click_down;
            (void)stick_x_active;
            (void)stick_y_active;
            (void)thumbstick_click_active;

            XrActionStateGetInfo pose_get_info{XR_TYPE_ACTION_STATE_GET_INFO};
            pose_get_info.action = g_aim_action;
            pose_get_info.subactionPath = g_hand_paths[hand];
            XrActionStatePose pose_state{XR_TYPE_ACTION_STATE_POSE};
            
            if (XR_SUCCEEDED(xrGetActionStatePose(g_session, &pose_get_info, &pose_state)) &&
                pose_state.isActive && g_aim_spaces[hand] != XR_NULL_HANDLE)
            {

                XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
                
                if (XR_SUCCEEDED(xrLocateSpace(g_aim_spaces[hand], g_space,
                                            predicted_display_time, &location)) &&
                    (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0 &&
                    (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0)
                {

                    input.aim_pose_valid = true;
                    input.aim_position[0] = location.pose.position.x;
                    input.aim_position[1] = location.pose.position.y;
                    input.aim_position[2] = location.pose.position.z;
                    input.aim_orientation[0] = location.pose.orientation.x;
                    input.aim_orientation[1] = location.pose.orientation.y;
                    input.aim_orientation[2] = location.pose.orientation.z;
                    input.aim_orientation[3] = location.pose.orientation.w;
                }
            }

            pose_get_info.action = g_grip_pose_action;
            XrActionStatePose grip_pose_state{XR_TYPE_ACTION_STATE_POSE};
            if (XR_SUCCEEDED(xrGetActionStatePose(g_session, &pose_get_info, &grip_pose_state)) &&
                grip_pose_state.isActive && g_grip_spaces[hand] != XR_NULL_HANDLE)
            {

                XrSpaceLocation grip_location{XR_TYPE_SPACE_LOCATION};
                if (XR_SUCCEEDED(xrLocateSpace(g_grip_spaces[hand], g_space,
                                            predicted_display_time, &grip_location)) &&
                    (grip_location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0 &&
                    (grip_location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0)
                {

                    input.grip_pose_valid = true;
                    input.grip_position[0] = grip_location.pose.position.x;
                    input.grip_position[1] = grip_location.pose.position.y;
                    input.grip_position[2] = grip_location.pose.position.z;
                    input.grip_orientation[0] = grip_location.pose.orientation.x;
                    input.grip_orientation[1] = grip_location.pose.orientation.y;
                    input.grip_orientation[2] = grip_location.pose.orientation.z;
                    input.grip_orientation[3] = grip_location.pose.orientation.w;
                }
            }
        }

        g_controller_input = next;

        const auto now = std::chrono::steady_clock::now();
        
        if (g_last_input_log == std::chrono::steady_clock::time_point{} ||
            now - g_last_input_log >= std::chrono::seconds(2))
        {

            app_log("openxr", "Controller raw: L[aim=%d gripPose=%d trig=%.2f touch=%d/%d manual=%d squeeze=%.2f stickX=%.2f stickY=%.2f] R[aim=%d gripPose=%d trig=%.2f touch=%d/%d manual=%d squeeze=%.2f stickX=%.2f stickY=%.2f]",
                    next.left.aim_pose_valid ? 1 : 0, next.left.grip_pose_valid ? 1 : 0,
                    next.left.trigger_value, next.left.trigger_touch_active ? 1 : 0,
                    next.left.trigger_touched ? 1 : 0, next.left.manual_toggle_down ? 1 : 0,
                    next.left.grip_value, next.left.thumbstick_x, next.left.thumbstick_y,
                    next.right.aim_pose_valid ? 1 : 0, next.right.grip_pose_valid ? 1 : 0,
                    next.right.trigger_value, next.right.trigger_touch_active ? 1 : 0,
                    next.right.trigger_touched ? 1 : 0, next.right.manual_toggle_down ? 1 : 0,
                    next.right.grip_value, next.right.thumbstick_x, next.right.thumbstick_y);
            g_last_input_log = now;
        }
    }

    bool create_instance_and_system(void)
    {

        const XrVersion preferred_api_version = XR_MAKE_VERSION(1, 1, 0);
        const XrVersion compatibility_api_version = XR_MAKE_VERSION(1, 0, 0);
        app_log("openxr", "Attempting OpenXR API 1.1; instance creation will fall back to 1.0 if required");

        uint32_t extension_count = 0;
        
        if (!xr_ok(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extension_count, nullptr),
                "xrEnumerateInstanceExtensionProperties(count)"))
        {

            return false;
        }

        std::vector<XrExtensionProperties> extensions(extension_count);
        
        for (XrExtensionProperties& extension : extensions)
        {

            extension.type = XR_TYPE_EXTENSION_PROPERTIES;
        }
        
        if (!xr_ok(xrEnumerateInstanceExtensionProperties(nullptr, extension_count, &extension_count,
                                                        extensions.data()),
                "xrEnumerateInstanceExtensionProperties"))
        {

            return false;
        }

        if (!has_extension(extensions, XR_KHR_OPENGL_ENABLE_EXTENSION_NAME))
        {

            set_status("The active OpenXR runtime does not advertise XR_KHR_opengl_enable. Select SteamVR as the OpenXR runtime.");
            
            return false;
        }

        std::vector<const char*> enabled_extensions = {XR_KHR_OPENGL_ENABLE_EXTENSION_NAME};
        const bool render_model_extension_available =
            has_extension(extensions, XR_EXT_RENDER_MODEL_EXTENSION_NAME);
        const bool interaction_render_model_extension_available =
            has_extension(extensions, XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME);
        bool controller_model_extensions_available =
            render_model_extension_available && interaction_render_model_extension_available;
        const bool uuid_extension_available = has_extension(extensions, XR_EXT_UUID_EXTENSION_NAME);
        if (!controller_model_extensions_available)
        {

            app_log("openxr", "Runtime controller models are unavailable; pointer rays will use tracked aim poses");
        }
        g_frame_profile_enabled = has_extension(extensions, kValveFrameInteractionExtension);
        
        if (g_frame_profile_enabled)
        {

            enabled_extensions.push_back(kValveFrameInteractionExtension);
            app_log("openxr", "Runtime advertises %s; enabling Steam Frame controller interaction profile",
                    kValveFrameInteractionExtension);
        }
        else
        {

            app_log("openxr", "Runtime does not advertise %s; using standard OpenXR compatibility bindings",
                    kValveFrameInteractionExtension);
        }
        
        g_generic_controller_enabled = has_extension(extensions, XR_KHR_GENERIC_CONTROLLER_EXTENSION_NAME);
        
        if (g_generic_controller_enabled)
        {

            enabled_extensions.push_back(XR_KHR_GENERIC_CONTROLLER_EXTENSION_NAME);
            app_log("openxr", "Enabling %s as a SteamVR controller-binding fallback",
                    XR_KHR_GENERIC_CONTROLLER_EXTENSION_NAME);
        }
        
        XrVersion created_api_version = preferred_api_version;
        bool controller_model_extensions_enabled = false;
        XrResult instance_result = XR_ERROR_API_VERSION_UNSUPPORTED;
        const auto try_create_instance = [&](XrVersion api_version, bool enable_controller_models,
                                             bool enable_uuid_extension) -> XrResult
        {

            std::vector<const char*> attempt_extensions = enabled_extensions;
            if (enable_uuid_extension)
            {
                attempt_extensions.push_back(XR_EXT_UUID_EXTENSION_NAME);
            }
            if (enable_controller_models)
            {
                attempt_extensions.push_back(XR_EXT_RENDER_MODEL_EXTENSION_NAME);
                attempt_extensions.push_back(XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME);
            }

            XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
            std::snprintf(create_info.applicationInfo.applicationName,
                        sizeof(create_info.applicationInfo.applicationName), "Tri_Player");
            create_info.applicationInfo.applicationVersion = 1;
            std::snprintf(create_info.applicationInfo.engineName,
                        sizeof(create_info.applicationInfo.engineName), "Tri_Player OpenGL Renderer");
            create_info.applicationInfo.engineVersion = 1;
            create_info.applicationInfo.apiVersion = api_version;
            create_info.enabledExtensionCount = static_cast<uint32_t>(attempt_extensions.size());
            create_info.enabledExtensionNames = attempt_extensions.data();

            XrInstance attempt_instance = XR_NULL_HANDLE;
            const XrResult result = xrCreateInstance(&create_info, &attempt_instance);
            if (XR_SUCCEEDED(result))
            {
                g_instance = attempt_instance;
                created_api_version = api_version;
                return result;
            }

            app_log("openxr", "xrCreateInstance rejected API %u.%u.%u%s (XrResult %d)",
                    XR_VERSION_MAJOR(api_version), XR_VERSION_MINOR(api_version),
                    XR_VERSION_PATCH(api_version),
                    enable_controller_models ? " with controller-model extensions" : "",
                    static_cast<int>(result));
            return result;
        };

        if (controller_model_extensions_available)
        {
            app_log("openxr", "Requesting runtime controller models through XR_EXT_render_model and XR_EXT_interaction_render_model with OpenXR 1.1");
            instance_result = try_create_instance(preferred_api_version, true, false);
            controller_model_extensions_enabled = XR_SUCCEEDED(instance_result);

            if (XR_FAILED(instance_result) && uuid_extension_available)
            {
                app_log("openxr", "Retrying controller-model extensions with OpenXR 1.0 and XR_EXT_uuid");
                instance_result = try_create_instance(compatibility_api_version, true, true);
                controller_model_extensions_enabled = XR_SUCCEEDED(instance_result);
            }
        }

        if (XR_FAILED(instance_result))
        {
            instance_result = try_create_instance(preferred_api_version, false, false);
        }
        if (XR_FAILED(instance_result))
        {
            instance_result = try_create_instance(compatibility_api_version, false, false);
            created_api_version = compatibility_api_version;
        }

        if (!xr_ok(instance_result, "xrCreateInstance"))
        {

            return false;
        }

        controller_model_extensions_available = controller_model_extensions_enabled;
        app_log("openxr", "OpenXR instance created using API %u.%u.%u; controller render models %s",
                XR_VERSION_MAJOR(created_api_version), XR_VERSION_MINOR(created_api_version),
                XR_VERSION_PATCH(created_api_version),
                controller_model_extensions_available ? "enabled" : "unavailable");
        if (!controller_model_extensions_available)
        {
            app_log("openxr", "Runtime controller models are unavailable; pointer rays remain enabled");
        }

        XrInstanceProperties instance_properties{XR_TYPE_INSTANCE_PROPERTIES};
        if (xr_ok(xrGetInstanceProperties(g_instance, &instance_properties), "xrGetInstanceProperties"))
        {

            app_log("openxr", "Runtime: %s (OpenXR %u.%u.%u)", instance_properties.runtimeName,
                    XR_VERSION_MAJOR(instance_properties.runtimeVersion),
                    XR_VERSION_MINOR(instance_properties.runtimeVersion),
                    XR_VERSION_PATCH(instance_properties.runtimeVersion));
        }

        XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
        system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        
        if (!xr_ok(xrGetSystem(g_instance, &system_info, &g_system), "xrGetSystem(HMD)"))
        {

            return false;
        }

        return true;
    }

    bool create_session(void)
    {

        PFN_xrGetOpenGLGraphicsRequirementsKHR get_requirements = nullptr;
        if (!xr_ok(xrGetInstanceProcAddr(g_instance, "xrGetOpenGLGraphicsRequirementsKHR",
                                        reinterpret_cast<PFN_xrVoidFunction*>(&get_requirements)),
                "xrGetInstanceProcAddr(xrGetOpenGLGraphicsRequirementsKHR)"))
        {

            return false;
        }

        XrGraphicsRequirementsOpenGLKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
        if (!xr_ok(get_requirements(g_instance, g_system, &requirements),
                "xrGetOpenGLGraphicsRequirementsKHR"))
        {

            return false;
        }

        HDC device_context = wglGetCurrentDC();
        HGLRC gl_context = wglGetCurrentContext();

        if (!device_context || !gl_context)
        {

            set_status("OpenXR startup requires the Tri_Player OpenGL context to be current.");

            return false;
        }

        GLint gl_major = 0;
        GLint gl_minor = 0;

        glGetIntegerv(GL_MAJOR_VERSION, &gl_major);
        glGetIntegerv(GL_MINOR_VERSION, &gl_minor);

        if (gl_major <= 0)
        {

            set_status("Could not query the current OpenGL context version for OpenXR.");

            return false;
        }

        const XrVersion current_gl_version = XR_MAKE_VERSION(gl_major, gl_minor, 0);
        if (current_gl_version < requirements.minApiVersionSupported ||
            current_gl_version > requirements.maxApiVersionSupported)
        {

            char min_version[48] = {};
            char max_version[48] = {};

            std::snprintf(min_version, sizeof(min_version), "%u.%u.%u",
                        XR_VERSION_MAJOR(requirements.minApiVersionSupported),
                        XR_VERSION_MINOR(requirements.minApiVersionSupported),
                        XR_VERSION_PATCH(requirements.minApiVersionSupported));
            std::snprintf(max_version, sizeof(max_version), "%u.%u.%u",
                        XR_VERSION_MAJOR(requirements.maxApiVersionSupported),
                        XR_VERSION_MINOR(requirements.maxApiVersionSupported),
                        XR_VERSION_PATCH(requirements.maxApiVersionSupported));
            set_status(std::string("OpenGL context version is outside the runtime's supported range (need ") +
                    min_version + " through " + max_version + ").");
            return false;
        }

        XrGraphicsBindingOpenGLWin32KHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR};
        binding.hDC = device_context;
        binding.hGLRC = gl_context;

        XrSessionCreateInfo session_info{XR_TYPE_SESSION_CREATE_INFO};
        session_info.next = &binding;
        session_info.systemId = g_system;
        
        if (!xr_ok(xrCreateSession(g_instance, &session_info, &g_session), "xrCreateSession"))
        {

            return false;
        }

        XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        space_info.poseInReferenceSpace.orientation.w = 1.0f;
        
        if (!xr_ok(xrCreateReferenceSpace(g_session, &space_info, &g_space), "xrCreateReferenceSpace(LOCAL)"))
        {

            return false;
        }

        XrReferenceSpaceCreateInfo view_space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        view_space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        view_space_info.poseInReferenceSpace.orientation.w = 1.0f;
        const XrResult view_space_result = xrCreateReferenceSpace(g_session, &view_space_info, &g_view_space);
        
        if (XR_FAILED(view_space_result))
        {

            g_view_space = XR_NULL_HANDLE;
            app_log("openxr", "VIEW reference space unavailable; head-relative panel placement will use the initial LOCAL pose");
        }

        if (!create_controller_actions())
        {

            app_log("openxr", "Controller action setup failed; headset video remains available without controller UI input");

            for (XrSpace& aim_space : g_aim_spaces)
            {

                if (aim_space != XR_NULL_HANDLE)
                {

                    xrDestroySpace(aim_space);
                    aim_space = XR_NULL_HANDLE;
                }
            }

            if (g_controller_action_set != XR_NULL_HANDLE)
            {

                xrDestroyActionSet(g_controller_action_set);
                g_controller_action_set = XR_NULL_HANDLE;
            }

            g_aim_action = XR_NULL_HANDLE;
            g_trigger_action = XR_NULL_HANDLE;
            g_trigger_touch_action = XR_NULL_HANDLE;
            g_select_action = XR_NULL_HANDLE;
            g_thumbstick_x_action = XR_NULL_HANDLE;
            g_thumbstick_y_action = XR_NULL_HANDLE;
            g_toggle_left_action = XR_NULL_HANDLE;
            g_toggle_right_action = XR_NULL_HANDLE;
            g_pause_action = XR_NULL_HANDLE;
            g_controller_actions_ready = false;
        }

        return true;
    }

    bool create_swapchains(void)
    {

        uint32_t view_count = 0;
        if (!xr_ok(xrEnumerateViewConfigurationViews(g_instance, g_system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                    0, &view_count, nullptr),
                "xrEnumerateViewConfigurationViews(count)"))
        {

            return false;
        }

        if (view_count != 2)
        {

            set_status("The active OpenXR runtime did not provide exactly two stereo views.");
            return false;
        }

        for (XrViewConfigurationView& view_config : g_view_configs)
        {

            view_config.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
        }

        if (!xr_ok(xrEnumerateViewConfigurationViews(g_instance, g_system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                    view_count, &view_count, g_view_configs.data()),
                "xrEnumerateViewConfigurationViews"))
        {

            return false;
        }

        uint32_t format_count = 0;
        
        if (!xr_ok(xrEnumerateSwapchainFormats(g_session, 0, &format_count, nullptr),
                "xrEnumerateSwapchainFormats(count)"))
        {

            return false;
        }
        std::vector<int64_t> formats(format_count);
        
        if (!xr_ok(xrEnumerateSwapchainFormats(g_session, format_count, &format_count, formats.data()),
                "xrEnumerateSwapchainFormats"))
        {

            return false;
        }

        int64_t selected_format = 0;
        
        if (std::find(formats.begin(), formats.end(), static_cast<int64_t>(GL_SRGB8_ALPHA8)) != formats.end())
        {

            selected_format = GL_SRGB8_ALPHA8;
        }
        else if (std::find(formats.begin(), formats.end(), static_cast<int64_t>(GL_RGBA8)) != formats.end())
        {

            selected_format = GL_RGBA8;
        }
        else
        {

            set_status("The OpenXR runtime does not expose an RGBA8-compatible OpenGL swapchain format.");
            return false;
        }

        g_color_format = selected_format;

        for (uint32_t eye_index = 0; eye_index < 2; ++eye_index)
        {

            EyeSwapchain& eye = g_eyes[eye_index];
            eye.width = static_cast<int>(g_view_configs[eye_index].recommendedImageRectWidth);
            eye.height = static_cast<int>(g_view_configs[eye_index].recommendedImageRectHeight);
            XrSwapchainCreateInfo swapchain_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            swapchain_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            swapchain_info.format = selected_format;
            swapchain_info.sampleCount = 1;
            swapchain_info.width = static_cast<uint32_t>(eye.width);
            swapchain_info.height = static_cast<uint32_t>(eye.height);
            swapchain_info.faceCount = 1;
            swapchain_info.arraySize = 1;
            swapchain_info.mipCount = 1;
            
            if (!xr_ok(xrCreateSwapchain(g_session, &swapchain_info, &eye.handle), "xrCreateSwapchain"))
            {

                return false;
            }

            uint32_t image_count = 0;
            
            if (!xr_ok(xrEnumerateSwapchainImages(eye.handle, 0, &image_count, nullptr),
                    "xrEnumerateSwapchainImages(count)"))
            {

                return false;
            }

            eye.images.resize(image_count);
            
            for (XrSwapchainImageOpenGLKHR& image : eye.images)
            {

                image.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
                image.next = nullptr;
            }

            if (!xr_ok(xrEnumerateSwapchainImages(eye.handle, image_count, &image_count,
                                                reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data())),
                    "xrEnumerateSwapchainImages"))
            {

                return false;
            }

            app_log("openxr", "%s eye swapchain: %dx%d images=%u format=0x%llX",
                    eye_index == 0 ? "Left" : "Right", eye.width, eye.height,
                    image_count, static_cast<unsigned long long>(selected_format));
        }

        return true;
    }

    bool create_controller_depth_buffers(void)
    {
        if (g_eyes[0].width <= 0 || g_eyes[0].height <= 0 ||
            g_eyes[1].width <= 0 || g_eyes[1].height <= 0 ||
            !g_gl.gen_renderbuffers || !g_gl.delete_renderbuffers ||
            !g_gl.bind_renderbuffer || !g_gl.renderbuffer_storage ||
            !g_gl.framebuffer_renderbuffer)
        {
            return false;
        }

        g_gl.gen_renderbuffers(static_cast<GLsizei>(g_controller_depth_buffers.size()),
                               g_controller_depth_buffers.data());
        if (std::any_of(g_controller_depth_buffers.begin(), g_controller_depth_buffers.end(),
                        [](GLuint value) { return value == 0; }))
        {
            if (g_gl.delete_renderbuffers)
            {
                g_gl.delete_renderbuffers(static_cast<GLsizei>(g_controller_depth_buffers.size()),
                                          g_controller_depth_buffers.data());
            }
            g_controller_depth_buffers = {};
            return false;
        }

        for (uint32_t eye_index = 0; eye_index < 2; ++eye_index)
        {
            g_gl.bind_renderbuffer(GL_RENDERBUFFER, g_controller_depth_buffers[eye_index]);
            g_gl.renderbuffer_storage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
                                      g_eyes[eye_index].width, g_eyes[eye_index].height);
        }
        g_gl.bind_renderbuffer(GL_RENDERBUFFER, 0);
        g_controller_depth_ready = true;
        app_log("openxr", "Controller depth buffers ready at full eye resolution: %dx%d per eye",
                g_eyes[0].width, g_eyes[0].height);
        return true;
    }

    bool choose_environment_blend_mode(void)
    {

        uint32_t count = 0;
        if (!xr_ok(xrEnumerateEnvironmentBlendModes(g_instance, g_system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                    0, &count, nullptr),
                "xrEnumerateEnvironmentBlendModes(count)"))
        {

            return false;
        }
        std::vector<XrEnvironmentBlendMode> modes(count);
        
        if (!xr_ok(xrEnumerateEnvironmentBlendModes(g_instance, g_system,
                                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                    count, &count, modes.data()),
                "xrEnumerateEnvironmentBlendModes"))
        {

            return false;
        }

        const bool opaque_available = std::find(modes.begin(), modes.end(),
            XR_ENVIRONMENT_BLEND_MODE_OPAQUE) != modes.end();
        const bool alpha_available = std::find(modes.begin(), modes.end(),
            XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) != modes.end();

        g_alpha_blend_available = opaque_available && alpha_available;
        g_alpha_blend_enabled = false;

        if (opaque_available)
        {

            g_default_blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        }
        else if (!modes.empty())
        {

            g_default_blend_mode = modes.front();
        }
        else
        {

            set_status("The OpenXR runtime did not provide an environment blend mode.");
            return false;
        }
        g_blend_mode = g_default_blend_mode;
        app_log("openxr", "Environment blend modes: opaque=%s alpha=%s; AR toggle=%s",
                opaque_available ? "yes" : "no", alpha_available ? "yes" : "no",
                g_alpha_blend_available ? "available" : "unavailable (requires both modes)");
        return true;
    }

    void process_events(void)
    {

        if (g_instance == XR_NULL_HANDLE)
        {

            return;
        }

        XrEventDataBuffer event_buffer{XR_TYPE_EVENT_DATA_BUFFER};

        while (xrPollEvent(g_instance, &event_buffer) == XR_SUCCESS)
        {

            if (event_buffer.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
            {

                const auto* state_event = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event_buffer);
                
                if (state_event->session == g_session)
                {

                    g_session_state = state_event->state;
                    app_log("openxr", "Session state changed: %d", static_cast<int>(g_session_state));
                    
                    if (g_session_state == XR_SESSION_STATE_READY && !g_session_running)
                    {

                        XrSessionBeginInfo begin_info{XR_TYPE_SESSION_BEGIN_INFO};
                        begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (xr_ok(xrBeginSession(g_session, &begin_info), "xrBeginSession"))
                        {

                            g_session_running = true;
                            reset_frame_timing_window();
                            set_status("OpenXR session running; headset stereo output active.");
                        }
                    }
                    else if (g_session_state == XR_SESSION_STATE_STOPPING && g_session_running)
                    {

                        if (xr_ok(xrEndSession(g_session), "xrEndSession"))
                        {

                            g_session_running = false;
                            set_status("OpenXR session stopped.");
                        }
                    }
                    else if (g_session_state == XR_SESSION_STATE_EXITING ||
                            g_session_state == XR_SESSION_STATE_LOSS_PENDING)
                    {

                        g_session_running = false;
                        set_status("OpenXR runtime requested session exit.");
                    }
                }
            }
            else if (event_buffer.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED)
            {

                app_log("openxr", "Controller interaction profile changed; refreshing active profile information");
                g_last_interaction_profiles = {XR_NULL_PATH, XR_NULL_PATH};
                vr_controller_models_mark_dirty();
            }
            else if (event_buffer.type == XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT)
            {

                app_log("openxr", "Runtime controller render models changed; refreshing controller meshes");
                vr_controller_models_mark_dirty();
            }
            else if (event_buffer.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
            {

                g_session_running = false;
                set_status("OpenXR runtime loss pending; restart headset output after SteamVR recovers.");
            }

            event_buffer = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    void quaternion_matrix(const float quaternion[4], GLfloat matrix[16])
    {

        const float x = quaternion[0];
        const float y = quaternion[1];
        const float z = quaternion[2];
        const float w = quaternion[3];
        const float xx = x * x;
        const float yy = y * y;
        const float zz = z * z;
        const float xy = x * y;
        const float xz = x * z;
        const float yz = y * z;
        const float wx = w * x;
        const float wy = w * y;
        const float wz = w * z;

        matrix[0] = 1.0f - 2.0f * (yy + zz);
        matrix[1] = 2.0f * (xy + wz);
        matrix[2] = 2.0f * (xz - wy);
        matrix[3] = 0.0f;
        matrix[4] = 2.0f * (xy - wz);
        matrix[5] = 1.0f - 2.0f * (xx + zz);
        matrix[6] = 2.0f * (yz + wx);
        matrix[7] = 0.0f;
        matrix[8] = 2.0f * (xz + wy);
        matrix[9] = 2.0f * (yz - wx);
        matrix[10] = 1.0f - 2.0f * (xx + yy);
        matrix[11] = 0.0f;
        matrix[12] = 0.0f;
        matrix[13] = 0.0f;
        matrix[14] = 0.0f;
        matrix[15] = 1.0f;
    }

    void rotate_vector_by_quaternion(const float quaternion[4], const float vector[3], float result[3])
    {
        const float tx = 2.0f * (quaternion[1] * vector[2] - quaternion[2] * vector[1]);
        const float ty = 2.0f * (quaternion[2] * vector[0] - quaternion[0] * vector[2]);
        const float tz = 2.0f * (quaternion[0] * vector[1] - quaternion[1] * vector[0]);
        result[0] = vector[0] + quaternion[3] * tx +
                    quaternion[1] * tz - quaternion[2] * ty;
        result[1] = vector[1] + quaternion[3] * ty +
                    quaternion[2] * tx - quaternion[0] * tz;
        result[2] = vector[2] + quaternion[3] * tz +
                    quaternion[0] * ty - quaternion[1] * tx;
    }

    bool intersect_pointer_ray_with_quad_plane(const float origin[3], const float direction[3],
                                               const XrPosef& pose, float* distance)
    {
        const float orientation[4] = {pose.orientation.x, pose.orientation.y,
                                      pose.orientation.z, pose.orientation.w};
        const float local_normal[3] = {0.0f, 0.0f, 1.0f};
        float normal[3] = {};
        rotate_vector_by_quaternion(orientation, local_normal, normal);
        const float denominator = direction[0] * normal[0] +
                                  direction[1] * normal[1] +
                                  direction[2] * normal[2];
        if (denominator >= -0.0001f) return false;

        const float to_plane[3] = {pose.position.x - origin[0],
                                   pose.position.y - origin[1],
                                   pose.position.z - origin[2]};
        const float ray_distance = (to_plane[0] * normal[0] +
                                    to_plane[1] * normal[1] +
                                    to_plane[2] * normal[2]) / denominator;
        if (ray_distance <= 0.02f || ray_distance > 10.0f) return false;

        *distance = ray_distance;
        return true;
    }

    bool normalize_vector(float value[3])
    {

        const float length = std::sqrt(value[0] * value[0] + value[1] * value[1] + value[2] * value[2]);
        if (length < 0.0001f) return false;
        value[0] /= length;
        value[1] /= length;
        value[2] /= length;
        return true;
    }

    void cross_product(const float left[3], const float right[3], float result[3])
    {

        result[0] = left[1] * right[2] - left[2] * right[1];
        result[1] = left[2] * right[0] - left[0] * right[2];
        result[2] = left[0] * right[1] - left[1] * right[0];
    }

    bool controller_models_should_render(void)
    {
        return vr_controller_models_enabled() && (g_panel_visible || g_keyboard_visible);
    }

    void draw_runtime_controller_models(const EyeSwapchain& eye, const XrView& view, bool depth_test)
    {
        if (!controller_models_should_render() || !g_gl.use_program) return;

        GLint previous_program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        g_gl.use_program(0);
        vr_controller_models_render(view, eye.width, eye.height, depth_test,
                                    g_controller_input.left.aim_pose_valid ||
                                        g_controller_input.left.grip_pose_valid,
                                    g_controller_input.right.aim_pose_valid ||
                                        g_controller_input.right.grip_pose_valid);
        g_gl.use_program(static_cast<GLuint>(previous_program));
    }

    bool ensure_projection_copy_texture(GLuint& texture, int& texture_width, int& texture_height,
                                        int width, int height)
    {
        if (width <= 0 || height <= 0 || g_color_format == 0) return false;

        GLint previous_texture_binding = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture_binding);
        if (!texture) glGenTextures(1, &texture);
        if (!texture)
        {
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
            return false;
        }

        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (texture_width != width || texture_height != height)
        {
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(g_color_format),
                         width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            GLint allocated_width = 0;
            GLint allocated_height = 0;
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &allocated_width);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &allocated_height);
            if (allocated_width != width || allocated_height != height)
            {
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
                return false;
            }
            texture_width = width;
            texture_height = height;
        }
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
        return true;
    }

    bool copy_acquired_surface_to_projection_texture(const EyeSwapchain& surface,
                                                      uint32_t image_index,
                                                      GLuint& texture,
                                                      int& texture_width,
                                                      int& texture_height)
    {
        if (image_index >= surface.images.size() || !surface.images[image_index].image ||
            !g_framebuffer || !g_gl.bind_framebuffer ||
            !ensure_projection_copy_texture(texture, texture_width, texture_height,
                                            surface.width, surface.height))
        {
            return false;
        }

        GLint previous_read_framebuffer = 0;
        GLint previous_texture_binding = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture_binding);
        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_framebuffer);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                            surface.width, surface.height);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        return true;
    }

    void draw_ui_quad_in_projection(const EyeSwapchain& target_eye, const XrView& view,
                                    GLuint surface_texture,
                                    const XrPosef& pose, const XrExtent2Df& size)
    {
        if (!surface_texture || size.width <= 0.0f || size.height <= 0.0f || !g_gl.use_program)
        {
            return;
        }

        GLint previous_program = 0;
        GLint previous_matrix_mode = GL_MODELVIEW;
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        glGetIntegerv(GL_MATRIX_MODE, &previous_matrix_mode);
        const GLboolean previous_framebuffer_srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
        glPushAttrib(GL_ALL_ATTRIB_BITS);
        g_gl.use_program(0);
        glDisable(GL_LIGHTING);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (g_color_format == GL_SRGB8_ALPHA8) glEnable(GL_FRAMEBUFFER_SRGB);
        else glDisable(GL_FRAMEBUFFER_SRGB);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, surface_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        glViewport(0, 0, target_eye.width, target_eye.height);

        const float near_clip = 0.03f;
        const float far_clip = 50.0f;
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glFrustum(near_clip * std::tan(view.fov.angleLeft),
                  near_clip * std::tan(view.fov.angleRight),
                  near_clip * std::tan(view.fov.angleDown),
                  near_clip * std::tan(view.fov.angleUp), near_clip, far_clip);

        const float inverse_view_orientation[4] = {
            -view.pose.orientation.x, -view.pose.orientation.y,
            -view.pose.orientation.z, view.pose.orientation.w
        };
        const float surface_orientation[4] = {
            pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w
        };
        GLfloat view_rotation[16] = {};
        GLfloat surface_rotation[16] = {};
        quaternion_matrix(inverse_view_orientation, view_rotation);
        quaternion_matrix(surface_orientation, surface_rotation);

        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glMultMatrixf(view_rotation);
        glTranslatef(-view.pose.position.x, -view.pose.position.y, -view.pose.position.z);
        glTranslatef(pose.position.x, pose.position.y, pose.position.z);
        glMultMatrixf(surface_rotation);

        const float half_width = size.width * 0.5f;
        const float half_height = size.height * 0.5f;
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f);
        glVertex3f(-half_width, -half_height, 0.0f);
        glTexCoord2f(1.0f, 0.0f);
        glVertex3f(half_width, -half_height, 0.0f);
        glTexCoord2f(1.0f, 1.0f);
        glVertex3f(half_width, half_height, 0.0f);
        glTexCoord2f(0.0f, 1.0f);
        glVertex3f(-half_width, half_height, 0.0f);
        glEnd();

        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(static_cast<GLenum>(previous_matrix_mode));
        glPopAttrib();
        if (previous_framebuffer_srgb) glEnable(GL_FRAMEBUFFER_SRGB);
        else glDisable(GL_FRAMEBUFFER_SRGB);
        g_gl.use_program(static_cast<GLuint>(previous_program));
    }

    void draw_projection_ui_surfaces(const EyeSwapchain& target_eye, const XrView& view)
    {
        if (g_panel_visible && g_panel_projection_texture_valid)
        {
            draw_ui_quad_in_projection(target_eye, view, g_panel_projection_texture,
                                       g_panel_pose, g_panel_size);
        }
        if (g_keyboard_visible && g_keyboard_projection_texture_valid)
        {
            draw_ui_quad_in_projection(target_eye, view, g_keyboard_projection_texture,
                                       g_keyboard_pose, g_keyboard_size);
        }
    }

    void draw_controller_models_in_projection(const EyeSwapchain& eye, uint32_t eye_index,
                                              const XrView& view)
    {
        if (!controller_models_should_render()) return;

        bool depth_test = false;
        bool depth_attached = false;
        if (g_controller_depth_ready && eye_index < g_controller_depth_buffers.size())
        {
            g_gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                                          g_controller_depth_buffers[eye_index]);
            if (g_gl.check_framebuffer_status(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                glDepthMask(GL_TRUE);
                glClearDepth(1.0);
                glClear(GL_DEPTH_BUFFER_BIT);
                depth_test = true;
                depth_attached = true;
            }
            else
            {
                app_log("openxr", "Full-resolution controller depth attachment incomplete for %s eye; rendering without depth testing",
                        eye_index == 0 ? "left" : "right");
                g_gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
            }
        }

        draw_runtime_controller_models(eye, view, depth_test);
        if (depth_attached)
        {
            g_gl.framebuffer_renderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
        }
    }

    void draw_controller_pointer_rays(const EyeSwapchain& eye, const XrView& view)
    {
        if ((!g_panel_visible && !g_keyboard_visible) || !g_gl.use_program) return;

        GLint previous_program = 0;
        GLint previous_matrix_mode = GL_MODELVIEW;
        GLint previous_viewport[4] = {};
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        glGetIntegerv(GL_MATRIX_MODE, &previous_matrix_mode);
        glGetIntegerv(GL_VIEWPORT, previous_viewport);
        glPushAttrib(GL_ALL_ATTRIB_BITS);

        g_gl.use_program(0);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_LIGHTING);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glViewport(0, 0, eye.width, eye.height);

        const float near_clip = 0.03f;
        const float far_clip = 50.0f;
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glFrustum(near_clip * std::tan(view.fov.angleLeft),
                  near_clip * std::tan(view.fov.angleRight),
                  near_clip * std::tan(view.fov.angleDown),
                  near_clip * std::tan(view.fov.angleUp), near_clip, far_clip);

        const float inverse_view_orientation[4] = {
            -view.pose.orientation.x, -view.pose.orientation.y,
            -view.pose.orientation.z, view.pose.orientation.w
        };
        GLfloat view_rotation[16] = {};
        quaternion_matrix(inverse_view_orientation, view_rotation);
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glMultMatrixf(view_rotation);
        glTranslatef(-view.pose.position.x, -view.pose.position.y, -view.pose.position.z);

        const VrControllerInputState* hands[] = {&g_controller_input.left, &g_controller_input.right};
        constexpr int kRaySegments = 32;
        constexpr float kRayHalfWidth = 0.00175f;
        constexpr float kFadeStart = 0.72f;
        for (int hand = 0; hand < 2; ++hand)
        {
            if (hand == g_manual_control_hand || !hands[hand]->aim_pose_valid) continue;

            const VrControllerInputState& input = *hands[hand];
            if (!controller_pointer_active(input, static_cast<size_t>(hand))) continue;

            const float origin[3] = {input.aim_position[0], input.aim_position[1], input.aim_position[2]};
            const float local_forward[3] = {0.0f, 0.0f, -1.0f};
            float direction[3] = {};
            rotate_vector_by_quaternion(input.aim_orientation, local_forward, direction);
            if (!normalize_vector(direction)) continue;

            float ray_length = 2.5f;
            float candidate_distance = 0.0f;
            bool has_menu_plane = false;
            if (g_panel_visible && intersect_pointer_ray_with_quad_plane(origin, direction,
                g_panel_pose, &candidate_distance))
            {
                ray_length = candidate_distance;
                has_menu_plane = true;
            }
            if (g_keyboard_visible && intersect_pointer_ray_with_quad_plane(origin, direction,
                g_keyboard_pose, &candidate_distance) &&
                (!has_menu_plane || candidate_distance < ray_length))
            {
                ray_length = candidate_distance;
                has_menu_plane = true;
            }
            if (has_menu_plane) ray_length = std::max(0.02f, ray_length - 0.003f);

            float toward_viewer[3] = {
                view.pose.position.x - origin[0],
                view.pose.position.y - origin[1],
                view.pose.position.z - origin[2]
            };
            const float viewer_along_ray = toward_viewer[0] * direction[0] +
                toward_viewer[1] * direction[1] + toward_viewer[2] * direction[2];
            for (int axis = 0; axis < 3; ++axis)
                toward_viewer[axis] -= direction[axis] * viewer_along_ray;

            float side[3] = {};
            if (!normalize_vector(toward_viewer))
            {
                const float fallback_up[3] = {0.0f, 1.0f, 0.0f};
                cross_product(direction, fallback_up, toward_viewer);
                if (!normalize_vector(toward_viewer))
                {
                    const float fallback_right[3] = {1.0f, 0.0f, 0.0f};
                    cross_product(direction, fallback_right, toward_viewer);
                    if (!normalize_vector(toward_viewer)) continue;
                }
            }
            cross_product(direction, toward_viewer, side);
            if (!normalize_vector(side)) continue;

            const float red = hand == 0 ? 0.25f : 0.52f;
            const float green = hand == 0 ? 0.78f : 0.86f;
            const float blue = 1.0f;
            glBegin(GL_TRIANGLE_STRIP);
            for (int segment = 0; segment <= kRaySegments; ++segment)
            {
                const float t = static_cast<float>(segment) / static_cast<float>(kRaySegments);
                const float fade_t = std::max(0.0f, std::min(1.0f,
                    (t - kFadeStart) / (1.0f - kFadeStart)));
                const float fade_curve = fade_t * fade_t * (3.0f - 2.0f * fade_t);
                const float alpha = 0.92f * (1.0f - fade_curve);
                const float center[3] = {
                    origin[0] + direction[0] * ray_length * t,
                    origin[1] + direction[1] * ray_length * t,
                    origin[2] + direction[2] * ray_length * t
                };
                glColor4f(red, green, blue, alpha);
                glVertex3f(center[0] - side[0] * kRayHalfWidth,
                           center[1] - side[1] * kRayHalfWidth,
                           center[2] - side[2] * kRayHalfWidth);
                glVertex3f(center[0] + side[0] * kRayHalfWidth,
                           center[1] + side[1] * kRayHalfWidth,
                           center[2] + side[2] * kRayHalfWidth);
            }
            glEnd();
        }

        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(static_cast<GLenum>(previous_matrix_mode));
        glPopAttrib();
        glViewport(previous_viewport[0], previous_viewport[1],
                   previous_viewport[2], previous_viewport[3]);
        g_gl.use_program(static_cast<GLuint>(previous_program));
    }

    void draw_manual_control_cylinder(const EyeSwapchain& eye, const XrView& view)
    {

        if (!g_manual_cylinder_visible || !g_gl.use_program)
        {

            return;
        }

        GLint previous_program = 0;
        GLint previous_matrix_mode = GL_MODELVIEW;
        GLint previous_viewport[4] = {};
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        glGetIntegerv(GL_MATRIX_MODE, &previous_matrix_mode);
        glGetIntegerv(GL_VIEWPORT, previous_viewport);
        glPushAttrib(GL_ALL_ATTRIB_BITS);

        g_gl.use_program(0);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_LIGHTING);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glShadeModel(GL_SMOOTH);
        glViewport(0, 0, eye.width, eye.height);

        const float near_clip = 0.03f;
        const float far_clip = 50.0f;
        const float tan_left = std::tan(view.fov.angleLeft);
        const float tan_right = std::tan(view.fov.angleRight);
        const float tan_down = std::tan(view.fov.angleDown);
        const float tan_up = std::tan(view.fov.angleUp);

        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glFrustum(near_clip * tan_left, near_clip * tan_right,
                  near_clip * tan_down, near_clip * tan_up,
                  near_clip, far_clip);

        const float inverse_view_orientation[4] = {
            -view.pose.orientation.x,
            -view.pose.orientation.y,
            -view.pose.orientation.z,
            view.pose.orientation.w
        };
        GLfloat view_rotation[16] = {};
        GLfloat model_rotation[16] = {};
        quaternion_matrix(inverse_view_orientation, view_rotation);
        const float model_orientation[4] = {
            g_manual_cylinder_pose.orientation.x,
            g_manual_cylinder_pose.orientation.y,
            g_manual_cylinder_pose.orientation.z,
            g_manual_cylinder_pose.orientation.w
        };
        quaternion_matrix(model_orientation, model_rotation);

        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glMultMatrixf(view_rotation);
        glTranslatef(-view.pose.position.x, -view.pose.position.y, -view.pose.position.z);
        glTranslatef(g_manual_cylinder_pose.position.x,
                     g_manual_cylinder_pose.position.y,
                     g_manual_cylinder_pose.position.z);
        glMultMatrixf(model_rotation);

        constexpr int segments = 32;
        constexpr float radius = 0.022f;
        constexpr float half_height = 0.075f;
        constexpr float pi = 3.14159265358979323846f;

        glBegin(GL_QUAD_STRIP);
        for (int segment = 0; segment <= segments; ++segment)
        {

            const float angle = 2.0f * pi * static_cast<float>(segment) / static_cast<float>(segments);
            const float x = radius * std::cos(angle);
            const float z = radius * std::sin(angle);
            glColor4f(0.035f, 0.20f, 0.76f, 1.0f);
            glVertex3f(x, -half_height, z);
            glColor4f(0.08f, 0.42f, 1.0f, 1.0f);
            glVertex3f(x, half_height, z);
        }
        glEnd();

        glBegin(GL_TRIANGLE_FAN);
        glColor4f(0.18f, 0.58f, 1.0f, 1.0f);
        glVertex3f(0.0f, half_height, 0.0f);
        for (int segment = 0; segment <= segments; ++segment)
        {

            const float angle = 2.0f * pi * static_cast<float>(segment) / static_cast<float>(segments);
            glVertex3f(radius * std::cos(angle), half_height,
                       radius * std::sin(angle));
        }
        glEnd();

        glBegin(GL_TRIANGLE_FAN);
        glColor4f(0.025f, 0.12f, 0.52f, 1.0f);
        glVertex3f(0.0f, -half_height, 0.0f);
        for (int segment = segments; segment >= 0; --segment)
        {

            const float angle = 2.0f * pi * static_cast<float>(segment) / static_cast<float>(segments);
            glVertex3f(radius * std::cos(angle), -half_height,
                       radius * std::sin(angle));
        }
        glEnd();

        glMatrixMode(GL_MODELVIEW);
        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(static_cast<GLenum>(previous_matrix_mode));
        glPopAttrib();
        glViewport(previous_viewport[0], previous_viewport[1],
                   previous_viewport[2], previous_viewport[3]);
        g_gl.use_program(static_cast<GLuint>(previous_program));
    }

    std::filesystem::path steamvr_background_path(void)
    {

        std::vector<std::filesystem::path> config_paths;
        std::vector<std::filesystem::path> runtime_paths;
        wchar_t local_app_data[MAX_PATH] = {};
        const DWORD local_app_data_length = GetEnvironmentVariableW(
            L"LOCALAPPDATA", local_app_data, static_cast<DWORD>((sizeof(local_app_data) / sizeof(local_app_data[0]))));
        if (local_app_data_length > 0 && local_app_data_length < (sizeof(local_app_data) / sizeof(local_app_data[0])))
        {
            const std::filesystem::path paths_file =
                std::filesystem::path(local_app_data) / L"openvr" / L"openvrpaths.vrpath";
            std::ifstream input(paths_file, std::ios::binary);
            if (input)
            {
                const nlohmann::json paths = nlohmann::json::parse(input, nullptr, false, true);
                if (paths.is_object())
                {
                    for (const char* key : {"config", "runtime"})
                    {
                        const auto found = paths.find(key);
                        if (found == paths.end() || !found->is_array()) continue;
                        for (const auto& entry : *found)
                        {
                            if (!entry.is_string()) continue;
                            try
                            {
                                const std::filesystem::path path = std::filesystem::u8path(entry.get<std::string>());
                                if (key[0] == 'c') config_paths.push_back(path);
                                else runtime_paths.push_back(path);
                            }
                            catch (...)
                            {
                            }
                        }
                    }
                }
            }
        }

        for (const std::filesystem::path& runtime_path : runtime_paths)
        {
            const std::filesystem::path candidate =
                runtime_path / L"resources" / L"backgrounds" / L"aurorasky.png";
            std::error_code error;
            if (std::filesystem::is_regular_file(candidate, error) && !error)
            {
                app_log("openxr", "Using SteamVR Aurora skybox asset: %ls", candidate.c_str());
                return candidate;
            }
        }

        for (const std::filesystem::path& config_path : config_paths)
        {
            std::ifstream input(config_path / L"steamvr.vrsettings", std::ios::binary);
            if (!input) continue;
            const nlohmann::json settings = nlohmann::json::parse(input, nullptr, false, true);
            if (!settings.is_object()) continue;
            const auto steamvr = settings.find("steamvr");
            if (steamvr == settings.end() || !steamvr->is_object()) continue;
            const auto background = steamvr->find("background");
            if (background == steamvr->end() || !background->is_string()) continue;
            try
            {
                std::filesystem::path selected = std::filesystem::u8path(background->get<std::string>());
                if (selected.is_relative())
                {
                    const std::filesystem::path config_relative = config_path / selected;
                    std::error_code config_error;
                    if (std::filesystem::is_regular_file(config_relative, config_error) && !config_error)
                    {
                        selected = config_relative;
                    }
                    else
                    {
                        bool found_in_runtime = false;
                        for (const std::filesystem::path& runtime_path : runtime_paths)
                        {
                            const std::filesystem::path runtime_relative =
                                runtime_path / L"resources" / L"backgrounds" / selected.filename();
                            std::error_code runtime_error;
                            if (std::filesystem::is_regular_file(runtime_relative, runtime_error) && !runtime_error)
                            {
                                selected = runtime_relative;
                                found_in_runtime = true;
                                break;
                            }
                        }
                        if (!found_in_runtime) continue;
                    }
                }
                std::error_code error;
                if (std::filesystem::is_regular_file(selected, error) && !error)
                {
                    app_log("openxr", "Using selected SteamVR background: %ls", selected.c_str());
                    return selected;
                }
            }
            catch (...)
            {
            }
        }

        for (const std::filesystem::path& runtime_path : runtime_paths)
        {
            for (const wchar_t* file_name : {L"viveNight.png", L"transition_background.png"})
            {
                const std::filesystem::path candidate = runtime_path / L"resources" / L"backgrounds" / file_name;
                std::error_code error;
                if (std::filesystem::is_regular_file(candidate, error) && !error)
                {
                    app_log("openxr", "Using SteamVR default background fallback: %ls", candidate.c_str());
                    return candidate;
                }
            }
        }

        wchar_t program_files_x86[MAX_PATH] = {};
        const DWORD program_files_length = GetEnvironmentVariableW(
            L"ProgramFiles(x86)", program_files_x86, static_cast<DWORD>((sizeof(program_files_x86) / sizeof(program_files_x86[0]))));
        if (program_files_length > 0 && program_files_length < (sizeof(program_files_x86) / sizeof(program_files_x86[0])))
        {
            const std::filesystem::path runtime_path =
                std::filesystem::path(program_files_x86) / L"Steam" / L"steamapps" / L"common" / L"SteamVR";
            for (const wchar_t* file_name : {L"aurorasky.png", L"viveNight.png", L"transition_background.png"})
            {
                const std::filesystem::path candidate = runtime_path / L"resources" / L"backgrounds" / file_name;
                std::error_code error;
                if (std::filesystem::is_regular_file(candidate, error) && !error)
                {
                    app_log("openxr", "Using SteamVR default background fallback: %ls", candidate.c_str());
                    return candidate;
                }
            }
        }

        return {};
    }

    bool load_steamvr_background_texture(void)
    {

        if (g_steamvr_background_texture) return true;
        if (g_steamvr_background_load_attempted) return false;
        g_steamvr_background_load_attempted = true;

        const std::filesystem::path path = steamvr_background_path();
        if (path.empty())
        {
            app_log("openxr", "No SteamVR background image was found; empty non-AR VR view will remain black");
            return false;
        }

        const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool uninitialize_com = com_result == S_OK || com_result == S_FALSE;
        if (FAILED(com_result) && com_result != RPC_E_CHANGED_MODE)
        {
            app_log("openxr", "SteamVR background COM initialization failed: 0x%08lX",
                    static_cast<unsigned long>(com_result));
            return false;
        }

        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        UINT width = 0;
        UINT height = 0;
        HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                          CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(result))
        {
            result = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                        WICDecodeMetadataCacheOnLoad, &decoder);
        }
        if (SUCCEEDED(result)) result = decoder->GetFrame(0, &frame);
        if (SUCCEEDED(result)) result = frame->GetSize(&width, &height);

        GLint maximum_texture_size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum_texture_size);
        const uint64_t pixel_count = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        if (SUCCEEDED(result) && width > 0 && height > 0 &&
            width <= static_cast<UINT>(std::numeric_limits<GLsizei>::max()) &&
            height <= static_cast<UINT>(std::numeric_limits<GLsizei>::max()) &&
            width <= std::numeric_limits<UINT>::max() / 4 &&
            pixel_count <= static_cast<uint64_t>(std::numeric_limits<UINT>::max() / 4) &&
            pixel_count <= static_cast<uint64_t>(std::numeric_limits<size_t>::max() / 4) &&
            (maximum_texture_size <= 0 ||
             (width <= static_cast<UINT>(maximum_texture_size) &&
              height <= static_cast<UINT>(maximum_texture_size))))
        {
            result = factory->CreateFormatConverter(&converter);
        }
        else if (SUCCEEDED(result))
        {
            result = E_INVALIDARG;
        }
        if (SUCCEEDED(result))
        {
            result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                            WICBitmapDitherTypeNone, nullptr, 0.0,
                                            WICBitmapPaletteTypeCustom);
        }

        std::vector<BYTE> pixels;
        if (SUCCEEDED(result))
        {
            const UINT stride = width * 4;
            pixels.resize(static_cast<size_t>(stride) * height);
            result = converter->CopyPixels(nullptr, stride,
                                           static_cast<UINT>(pixels.size()), pixels.data());
        }

        if (SUCCEEDED(result))
        {
            for (size_t index = 3; index < pixels.size(); index += 4) pixels[index] = 255;
        }

        converter.Reset();
        frame.Reset();
        decoder.Reset();
        factory.Reset();
        if (uninitialize_com) CoUninitialize();
        if (FAILED(result))
        {
            app_log("openxr", "Could not decode SteamVR background '%ls': 0x%08lX",
                    path.c_str(), static_cast<unsigned long>(result));
            return false;
        }

        GLint previous_active_texture = GL_TEXTURE0;
        GLint previous_texture = 0;
        GLint previous_unpack_alignment = 4;
        if (g_gl.active_texture)
        {
            glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
            g_gl.active_texture(GL_TEXTURE0);
        }
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment);
        while (glGetError() != GL_NO_ERROR)
        {
        }

        GLuint texture = 0;
        glGenTextures(1, &texture);
        if (texture)
        {
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                         static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                         0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        }
        const GLenum upload_error = glGetError();
        glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
        if (g_gl.active_texture) g_gl.active_texture(static_cast<GLenum>(previous_active_texture));

        if (!texture || upload_error != GL_NO_ERROR)
        {
            if (texture) glDeleteTextures(1, &texture);
            app_log("openxr", "Could not upload SteamVR background texture (OpenGL error 0x%04X)",
                    static_cast<unsigned int>(upload_error));
            return false;
        }

        g_steamvr_background_texture = texture;
        g_steamvr_background_width = static_cast<int>(width);
        g_steamvr_background_height = static_cast<int>(height);
        app_log("openxr", "SteamVR background loaded: %ux%u", width, height);
        return true;
    }

    bool render_eye(uint32_t eye_index,
                    const XrView& view,
                    const unsigned int source_texture,
                    const int source_width,
                    const int source_height,
                    const VideoFormat& format,
                    bool image_source,
                    bool steamvr_background,
                    unsigned int environment_background_texture)
    {

        EyeSwapchain& eye = g_eyes[eye_index];
        XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        uint32_t image_index = 0;
        if (!xr_ok(xrAcquireSwapchainImage(eye.handle, &acquire_info, &image_index),
                eye_index == 0 ? "xrAcquireSwapchainImage(left)" : "xrAcquireSwapchainImage(right)"))
        {

            return false;
        }

        XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait_info.timeout = XR_INFINITE_DURATION;
        if (!xr_ok(xrWaitSwapchainImage(eye.handle, &wait_info),
                eye_index == 0 ? "xrWaitSwapchainImage(left)" : "xrWaitSwapchainImage(right)"))
        {

            return false;
        }

        const GLuint texture = eye.images[image_index].image;
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
        g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        
        if (g_gl.check_framebuffer_status(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {

            XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(eye.handle, &release_info);
            set_status("The OpenXR eye swapchain framebuffer is incomplete.");
            return false;
        }

        if (!source_texture || source_width <= 0 || source_height <= 0)
        {

            GLint previous_viewport[4] = {};
            GLfloat previous_clear_color[4] = {};
            GLboolean previous_color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
            const GLboolean previous_scissor = glIsEnabled(GL_SCISSOR_TEST);

            glGetIntegerv(GL_VIEWPORT, previous_viewport);
            glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);
            glGetBooleanv(GL_COLOR_WRITEMASK, previous_color_mask);

            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glViewport(0, 0, eye.width, eye.height);
            glClearColor(0.0f, 0.0f, 0.0f, g_alpha_blend_enabled ? 0.0f : 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            if (controller_models_should_render())
            {
                draw_projection_ui_surfaces(eye, view);
                draw_controller_models_in_projection(eye, eye_index, view);
            }
            draw_controller_pointer_rays(eye, view);
            draw_manual_control_cylinder(eye, view);

            if (previous_scissor) glEnable(GL_SCISSOR_TEST);
            glColorMask(previous_color_mask[0], previous_color_mask[1],
                        previous_color_mask[2], previous_color_mask[3]);
            glViewport(previous_viewport[0], previous_viewport[1],
                    previous_viewport[2], previous_viewport[3]);
            glClearColor(previous_clear_color[0], previous_clear_color[1],
                        previous_clear_color[2], previous_clear_color[3]);

            XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            return xr_ok(xrReleaseSwapchainImage(eye.handle, &release_info),
                        eye_index == 0 ? "xrReleaseSwapchainImage(left)" : "xrReleaseSwapchainImage(right)");
        }

        const float orientation[4] = {
            view.pose.orientation.x,
            view.pose.orientation.y,
            view.pose.orientation.z,
            view.pose.orientation.w
        };

        if (image_source && !g_image_world_orientation_locked)
        {

            float length_squared = 0.0f;
            for (int i = 0; i < 4; ++i)
            {

                length_squared += orientation[i] * orientation[i];
            }
            if (length_squared > 0.000001f)
            {

                const float inverse_length = 1.0f / std::sqrt(length_squared);
                for (int i = 0; i < 4; ++i)
                {

                    g_image_world_orientation[i] = orientation[i] * inverse_length;
                }
                g_image_world_orientation_locked = true;
            }
        }
        const float* flat_world_orientation = image_source
            ? g_image_world_orientation
            : g_flat_perspective_world_orientation;
        const bool flat_world_locked = image_source
            ? g_image_world_orientation_locked
            : (g_flat_perspective_world_locked && format.projection == VrProjection::Perspective);

        if (image_source && !g_image_world_position_locked && g_head_pose_valid)
        {

            for (int i = 0; i < 3; ++i)
            {

                g_image_world_position[i] = g_head_position[i];
            }
            g_image_world_position_locked = true;
        }

        const bool gpu_timing_started = begin_eye_gpu_timing(eye_index);
        bool rendered = false;
        if (image_source && g_image_world_position_locked &&
            g_image_world_orientation_locked)
        {

            const float eye_position[3] = {
                view.pose.position.x, view.pose.position.y, view.pose.position.z
            };
            const float tan_left = std::tan(view.fov.angleLeft);
            const float tan_right = std::tan(view.fov.angleRight);
            const float tan_down = std::tan(view.fov.angleDown);
            const float tan_up = std::tan(view.fov.angleUp);
            bool environment_underlay_rendered = false;
            if (!g_alpha_blend_enabled && environment_background_texture != 0)
            {
                VideoFormat environment_format{};
                environment_format.projection = VrProjection::Equirectangular;
                environment_format.stereo = VrStereo::Mono;
                environment_format.aspect = VrAspect::Auto;
                environment_format.fov_degrees = 360;
                environment_format.pixel_aspect_ratio = 1.0;
                environment_format.stereo_horizontal_offset = 0.0;
                environment_format.stereo_swap_eyes = false;
                environment_underlay_rendered = vr_preview_render_openxr_eye(
                    environment_background_texture, g_steamvr_background_width,
                    g_steamvr_background_height, g_framebuffer, eye.width, eye.height,
                    static_cast<int>(eye_index), environment_format,
                    tan_left, tan_right, tan_down, tan_up, orientation,
                    flat_world_orientation, flat_world_locked, false, 0,
                    0.0f, 0.0f, 90.0f, false);
            }

            if (manga_scene_renderer_is_enabled())
            {
                rendered = manga_scene_renderer_render_openxr_eye(
                    eye.width, eye.height, eye_position, orientation,
                    g_image_world_position, g_image_world_orientation,
                    tan_left, tan_right, tan_down, tan_up,
                    g_alpha_blend_enabled, environment_underlay_rendered);
            }
            if (!rendered)
            {

                rendered = manga_scene_renderer_render_flat_openxr_eye(
                    source_texture, source_width, source_height,
                    eye.width, eye.height, eye_position, orientation,
                    g_image_world_position, g_image_world_orientation,
                    tan_left, tan_right, tan_down, tan_up,
                    g_image_zoom_scale, g_alpha_blend_enabled, environment_underlay_rendered);
            }
        }
        if (!rendered)
        {

            rendered = vr_preview_render_openxr_eye(
                source_texture, source_width, source_height, g_framebuffer,
                eye.width, eye.height, static_cast<int>(eye_index), format,
                std::tan(view.fov.angleLeft), std::tan(view.fov.angleRight),
                std::tan(view.fov.angleDown), std::tan(view.fov.angleUp), orientation,
                flat_world_orientation, flat_world_locked,
                g_alpha_blend_enabled, environment_background_texture,
                steamvr_background ? 0.0f : g_video_view_yaw,
                steamvr_background ? 0.0f : g_video_view_pitch,
                steamvr_background ? 90.0f : g_video_view_fov);
        }
        if (controller_models_should_render())
        {
            g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
            g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            draw_projection_ui_surfaces(eye, view);
            draw_controller_models_in_projection(eye, eye_index, view);
        }
        draw_controller_pointer_rays(eye, view);
        draw_manual_control_cylinder(eye, view);
        end_eye_gpu_timing(eye_index, gpu_timing_started);

        XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const bool released = xr_ok(xrReleaseSwapchainImage(eye.handle, &release_info),
                                    eye_index == 0 ? "xrReleaseSwapchainImage(left)" : "xrReleaseSwapchainImage(right)");
        return rendered && released;
    }
}

bool vr_session_initialize(void)
{

    if (g_instance != XR_NULL_HANDLE)
    {

        return true;
    }

    if (!create_instance_and_system() || !create_session() || !load_gl_functions() ||
        !create_swapchains() || !choose_environment_blend_mode())
    {

        destroy_resources();
        return false;
    }

    g_gl.gen_framebuffers(1, &g_framebuffer);
    
    if (!g_framebuffer)
    {

        set_status("Could not create the OpenXR framebuffer.");
        destroy_resources();

        return false;
    }

    if (!create_controller_depth_buffers())
    {
        app_log("openxr", "Controller depth buffers unavailable; rendering controller models without depth testing");
    }
    vr_controller_models_initialize(g_instance, g_session, g_space, g_hand_paths.data());
    initialize_gpu_timing();
    set_status("OpenXR initialized. Waiting for SteamVR to make the headset session ready.");

    return true;
}

void vr_session_shutdown(void)
{

    if (g_instance == XR_NULL_HANDLE)
    {

        return;
    }

    if (g_session_running && g_session != XR_NULL_HANDLE)
    {

        xrRequestExitSession(g_session);

        for (int attempt = 0; attempt < 100 && g_session_running; ++attempt)
        {

            process_events();
            if (g_session_running) Sleep(5);
        }
    }

    destroy_resources();
    set_status("OpenXR stopped.");
}

bool vr_session_is_initialized(void)
{

    return g_instance != XR_NULL_HANDLE;
}

bool vr_session_is_running(void)
{

    return g_session_running;
}

bool vr_session_alpha_blend_available(void)
{

    return g_alpha_blend_available;
}

bool vr_session_alpha_blend_enabled(void)
{

    return g_alpha_blend_enabled;
}

bool vr_session_set_alpha_blend_enabled(bool enabled)
{

    if (g_instance == XR_NULL_HANDLE || (enabled && !g_alpha_blend_available))
    {

        return false;
    }

    g_alpha_blend_enabled = enabled;
    g_blend_mode = enabled ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : g_default_blend_mode;
    app_log("openxr", "AR alpha blend %s", enabled ? "enabled" : "disabled; using default blend mode");

    return true;
}

bool vr_session_get_recommended_eye_size(int* width, int* height)
{

    if (!width || !height)
    {

        return false;
    }

    int recommended_width = 0;
    int recommended_height = 0;

    for (const EyeSwapchain& eye : g_eyes)
    {

        recommended_width = std::max(recommended_width, eye.width);
        recommended_height = std::max(recommended_height, eye.height);
    }

    if (recommended_width <= 0 || recommended_height <= 0)
    {

        return false;
    }

    *width = recommended_width;
    *height = recommended_height;

    return true;
}

const char* vr_session_status(void)
{

    return g_status.c_str();
}

void vr_session_get_input_state(VrSessionInputState* state)
{

    if (state)
    {

        *state = g_controller_input;
    }
}

bool vr_session_consume_panel_toggle(void)
{

    const bool pending = g_panel_toggle_pending;
    g_panel_toggle_pending = false;

    return pending;
}

bool vr_session_consume_pause(void)
{

    const bool pending = g_pause_pending;
    g_pause_pending = false;

    return pending;
}

bool vr_session_consume_zoom_reset(void)
{

    const bool pending = g_zoom_reset_pending;
    g_zoom_reset_pending = false;

    return pending;
}

bool vr_session_get_head_pose(float position[3], float orientation_xyzw[4])
{

    if (!g_head_pose_valid || !position || !orientation_xyzw)
    {

        return false;
    }
    for (int i = 0; i < 3; ++i) position[i] = g_head_position[i];
    for (int i = 0; i < 4; ++i) orientation_xyzw[i] = g_head_orientation[i];

    return true;
}

bool vr_session_get_panel_pose(float position[3], float orientation_xyzw[4])
{
    if (g_session == XR_NULL_HANDLE || !position || !orientation_xyzw)
    {
        return false;
    }
    position[0] = g_panel_pose.position.x;
    position[1] = g_panel_pose.position.y;
    position[2] = g_panel_pose.position.z;

    orientation_xyzw[0] = g_panel_pose.orientation.x;
    orientation_xyzw[1] = g_panel_pose.orientation.y;
    orientation_xyzw[2] = g_panel_pose.orientation.z;
    orientation_xyzw[3] = g_panel_pose.orientation.w;

    return true;
}

float vr_session_get_panel_scale(void)
{

    return g_panel_size.width / 1.70f;
}

bool vr_session_panel_begin(int width, int height)
{

    if (!g_session_running || g_session == XR_NULL_HANDLE || g_panel_acquired || width <= 0 ||
        height <= 0 || g_color_format == 0 || g_framebuffer == 0 || !g_gl.bind_framebuffer)
    {

        return false;
    }

    if (g_panel.handle != XR_NULL_HANDLE && (g_panel.width != width || g_panel.height != height))
    {

        xrDestroySwapchain(g_panel.handle);
        g_panel = EyeSwapchain();
        g_panel_has_image = false;
        g_panel_texture_dimensions_logged = false;
        g_panel_projection_texture_valid = false;
    }

    if (g_panel.handle == XR_NULL_HANDLE)
    {

        XrSwapchainCreateInfo swapchain_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        swapchain_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        swapchain_info.format = g_color_format;
        swapchain_info.sampleCount = 1;
        swapchain_info.width = static_cast<uint32_t>(width);
        swapchain_info.height = static_cast<uint32_t>(height);
        swapchain_info.faceCount = 1;
        swapchain_info.arraySize = 1;
        swapchain_info.mipCount = 1;
        EyeSwapchain created;
        created.width = width;
        created.height = height;

        if (!xr_ok(xrCreateSwapchain(g_session, &swapchain_info, &created.handle), "xrCreateSwapchain(panel)"))
        {

            return false;
        }

        uint32_t image_count = 0;

        if (!xr_ok(xrEnumerateSwapchainImages(created.handle, 0, &image_count, nullptr),
                   "xrEnumerateSwapchainImages(panel count)"))
        {

            xrDestroySwapchain(created.handle);
            return false;
        }
        created.images.resize(image_count);
        for (XrSwapchainImageOpenGLKHR& image : created.images)
        {

            image.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
            image.next = nullptr;
        }
        if (!xr_ok(xrEnumerateSwapchainImages(created.handle, image_count, &image_count,
                                               reinterpret_cast<XrSwapchainImageBaseHeader*>(created.images.data())),
                   "xrEnumerateSwapchainImages(panel)"))
        {

            xrDestroySwapchain(created.handle);
            return false;
        }
        g_panel = created;
        app_log("openxr", "UI panel swapchain: %dx%d images=%u format=0x%llX",
                width, height, image_count, static_cast<unsigned long long>(g_color_format));
    }

    XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t image_index = 0;

    if (!xr_ok(xrAcquireSwapchainImage(g_panel.handle, &acquire_info, &image_index),
               "xrAcquireSwapchainImage(panel)"))
    {

        return false;
    }
    XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait_info.timeout = XR_INFINITE_DURATION;

    if (!xr_ok(xrWaitSwapchainImage(g_panel.handle, &wait_info), "xrWaitSwapchainImage(panel)"))
    {

        return false;
    }
    g_panel_acquired = true;
    g_panel.acquired_image_index = image_index;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &g_panel_prev_read_fb);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &g_panel_prev_draw_fb);
    glGetIntegerv(GL_VIEWPORT, g_panel_prev_viewport);

    g_panel_prev_scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    g_panel_prev_srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB) == GL_TRUE;

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
    g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                g_panel.images[image_index].image, 0);
    if (!g_panel_texture_dimensions_logged)
    {

        GLint previous_texture_binding = 0;
        GLint texture_width = 0;
        GLint texture_height = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture_binding);
        glBindTexture(GL_TEXTURE_2D, g_panel.images[image_index].image);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &texture_width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &texture_height);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
        app_log("openxr", "UI panel texture: requested=%dx%d actual=%dx%d texture=%u framebuffer=%u",
                g_panel.width, g_panel.height, texture_width, texture_height,
                static_cast<unsigned int>(g_panel.images[image_index].image),
                static_cast<unsigned int>(g_framebuffer));
        g_panel_texture_dimensions_logged = true;
    }
    if (g_gl.check_framebuffer_status(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {

        set_status("The OpenXR UI panel framebuffer is incomplete.");
        vr_session_panel_end();
        return false;
    }

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, width, height);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

void vr_session_panel_end(void)
{

    if (!g_panel_acquired)
    {

        return;
    }

    const bool projection_texture_ready = controller_models_should_render() &&
        copy_acquired_surface_to_projection_texture(g_panel, g_panel.acquired_image_index,
            g_panel_projection_texture, g_panel_projection_texture_width,
            g_panel_projection_texture_height);

    if (g_panel_prev_scissor) { glEnable(GL_SCISSOR_TEST); }
    if (g_panel_prev_srgb) { glEnable(GL_FRAMEBUFFER_SRGB); }
    glViewport(g_panel_prev_viewport[0], g_panel_prev_viewport[1],
               g_panel_prev_viewport[2], g_panel_prev_viewport[3]);
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(g_panel_prev_read_fb));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(g_panel_prev_draw_fb));

    XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (xr_ok(xrReleaseSwapchainImage(g_panel.handle, &release_info), "xrReleaseSwapchainImage(panel)"))
    {

        g_panel.last_released_image_index = g_panel.acquired_image_index;
        g_panel_has_image = true;
        g_panel_projection_texture_valid = projection_texture_ready;
    }
    else
    {
        g_panel_projection_texture_valid = false;
    }

    g_panel_acquired = false;
}


bool vr_session_keyboard_begin(int width, int height)
{

    if (!g_session_running || g_session == XR_NULL_HANDLE || g_keyboard_acquired || width <= 0 ||
        height <= 0 || g_color_format == 0 || g_framebuffer == 0 || !g_gl.bind_framebuffer)
    {

        return false;
    }

    if (g_keyboard.handle != XR_NULL_HANDLE && (g_keyboard.width != width || g_keyboard.height != height))
    {

        xrDestroySwapchain(g_keyboard.handle);
        g_keyboard = EyeSwapchain();
        g_keyboard_has_image = false;
        g_keyboard_texture_dimensions_logged = false;
        g_keyboard_projection_texture_valid = false;
    }

    if (g_keyboard.handle == XR_NULL_HANDLE)
    {

        XrSwapchainCreateInfo swapchain_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        swapchain_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        swapchain_info.format = g_color_format;
        swapchain_info.sampleCount = 1;
        swapchain_info.width = static_cast<uint32_t>(width);
        swapchain_info.height = static_cast<uint32_t>(height);
        swapchain_info.faceCount = 1;
        swapchain_info.arraySize = 1;
        swapchain_info.mipCount = 1;
        EyeSwapchain created;
        created.width = width;
        created.height = height;

        if (!xr_ok(xrCreateSwapchain(g_session, &swapchain_info, &created.handle), "xrCreateSwapchain(keyboard)"))
        {

            return false;
        }

        uint32_t image_count = 0;

        if (!xr_ok(xrEnumerateSwapchainImages(created.handle, 0, &image_count, nullptr),
                   "xrEnumerateSwapchainImages(keyboard count)"))
        {

            xrDestroySwapchain(created.handle);
            return false;
        }
        created.images.resize(image_count);
        for (XrSwapchainImageOpenGLKHR& image : created.images)
        {

            image.type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
            image.next = nullptr;
        }
        if (!xr_ok(xrEnumerateSwapchainImages(created.handle, image_count, &image_count,
                                               reinterpret_cast<XrSwapchainImageBaseHeader*>(created.images.data())),
                   "xrEnumerateSwapchainImages(keyboard)"))
        {

            xrDestroySwapchain(created.handle);
            return false;
        }
        g_keyboard = created;
        app_log("openxr", "UI keyboard swapchain: %dx%d images=%u format=0x%llX",
                width, height, image_count, static_cast<unsigned long long>(g_color_format));
    }

    XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t image_index = 0;

    if (!xr_ok(xrAcquireSwapchainImage(g_keyboard.handle, &acquire_info, &image_index),
               "xrAcquireSwapchainImage(keyboard)"))
    {

        return false;
    }
    XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait_info.timeout = XR_INFINITE_DURATION;

    if (!xr_ok(xrWaitSwapchainImage(g_keyboard.handle, &wait_info), "xrWaitSwapchainImage(keyboard)"))
    {

        return false;
    }
    g_keyboard_acquired = true;
    g_keyboard.acquired_image_index = image_index;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &g_keyboard_prev_read_fb);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &g_keyboard_prev_draw_fb);
    glGetIntegerv(GL_VIEWPORT, g_keyboard_prev_viewport);

    g_keyboard_prev_scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    g_keyboard_prev_srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB) == GL_TRUE;

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
    g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                g_keyboard.images[image_index].image, 0);
    if (!g_keyboard_texture_dimensions_logged)
    {

        GLint previous_texture_binding = 0;
        GLint texture_width = 0;
        GLint texture_height = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture_binding);
        glBindTexture(GL_TEXTURE_2D, g_keyboard.images[image_index].image);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &texture_width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &texture_height);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture_binding));
        app_log("openxr", "UI keyboard texture: requested=%dx%d actual=%dx%d texture=%u framebuffer=%u",
                g_keyboard.width, g_keyboard.height, texture_width, texture_height,
                static_cast<unsigned int>(g_keyboard.images[image_index].image),
                static_cast<unsigned int>(g_framebuffer));
        g_keyboard_texture_dimensions_logged = true;
    }
    if (g_gl.check_framebuffer_status(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {

        set_status("The OpenXR UI keyboard framebuffer is incomplete.");
        vr_session_keyboard_end();
        return false;
    }

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, width, height);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

void vr_session_keyboard_end(void)
{

    if (!g_keyboard_acquired)
    {

        return;
    }

    const bool projection_texture_ready = controller_models_should_render() &&
        copy_acquired_surface_to_projection_texture(g_keyboard, g_keyboard.acquired_image_index,
            g_keyboard_projection_texture, g_keyboard_projection_texture_width,
            g_keyboard_projection_texture_height);

    if (g_keyboard_prev_scissor) { glEnable(GL_SCISSOR_TEST); }
    if (g_keyboard_prev_srgb) { glEnable(GL_FRAMEBUFFER_SRGB); }
    glViewport(g_keyboard_prev_viewport[0], g_keyboard_prev_viewport[1],
               g_keyboard_prev_viewport[2], g_keyboard_prev_viewport[3]);
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(g_keyboard_prev_read_fb));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(g_keyboard_prev_draw_fb));

    XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (xr_ok(xrReleaseSwapchainImage(g_keyboard.handle, &release_info), "xrReleaseSwapchainImage(keyboard)"))
    {

        g_keyboard.last_released_image_index = g_keyboard.acquired_image_index;
        g_keyboard_has_image = true;
        g_keyboard_projection_texture_valid = projection_texture_ready;
    }
    else
    {
        g_keyboard_projection_texture_valid = false;
    }

    g_keyboard_acquired = false;
}

void vr_session_set_manual_control_scene_active(bool active)
{

    g_manual_control_scene_active = active;
}

void vr_session_set_manual_control_hand(int hand)
{

    g_manual_control_hand = hand >= 0 && hand < 2 ? hand : -1;
    vr_controller_models_set_manual_hand(g_manual_control_hand);
}

void vr_session_set_manual_control_cylinder(bool visible, const float position[3],
                                            const float orientation_xyzw[4])
{

    g_manual_cylinder_visible = visible && position && orientation_xyzw;
    if (!g_manual_cylinder_visible)
    {

        return;
    }
    g_manual_cylinder_pose.position = {position[0], position[1], position[2]};
    g_manual_cylinder_pose.orientation = {orientation_xyzw[0], orientation_xyzw[1],
                                          orientation_xyzw[2], orientation_xyzw[3]};
}

void vr_session_set_video_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees)
{

    if (!std::isfinite(yaw_degrees) || !std::isfinite(pitch_degrees) || !std::isfinite(camera_fov_degrees))
    {

        return;
    }

    g_video_view_yaw = std::fmod(yaw_degrees, 360.0f);
    g_video_view_pitch = std::clamp(pitch_degrees, -89.0f, 89.0f);
    g_video_view_fov = std::clamp(camera_fov_degrees, 35.0f, 120.0f);
}

void vr_session_set_image_zoom(float zoom_scale)
{

    if (std::isfinite(zoom_scale))
    {

        g_image_zoom_scale = std::clamp(zoom_scale, 0.25f, 4.0f);
    }
}

void vr_session_reset_image_anchor(void)
{

    g_image_world_orientation_locked = false;
    g_image_world_position_locked = false;
}

void vr_session_set_flat_perspective_world_orientation(const float orientation_xyzw[4], bool enabled)
{

    if (!enabled || !orientation_xyzw)
    {

        g_flat_perspective_world_locked = false;
        g_image_world_orientation_locked = false;
        g_image_world_position_locked = false;
        return;
    }

    float length_squared = 0.0f;
    
    for (int i = 0; i < 4; ++i)
    {

        if (!std::isfinite(orientation_xyzw[i]))
        {

            g_flat_perspective_world_locked = false;
            g_image_world_orientation_locked = false;
            g_image_world_position_locked = false;
            return;
        }
        length_squared += orientation_xyzw[i] * orientation_xyzw[i];
    }
    if (length_squared < 0.000001f)
    {

        g_flat_perspective_world_locked = false;
        g_image_world_orientation_locked = false;
        g_image_world_position_locked = false;

        return;
    }
    const float inverse_length = 1.0f / std::sqrt(length_squared);
    
    for (int i = 0; i < 4; ++i)
    {

        g_flat_perspective_world_orientation[i] = orientation_xyzw[i] * inverse_length;
    }

    g_flat_perspective_world_locked = true;
    for (int i = 0; i < 4; ++i)
    {

        g_image_world_orientation[i] = g_flat_perspective_world_orientation[i];
    }
    g_image_world_orientation_locked = true;
    if (!g_image_world_position_locked && g_head_pose_valid)
    {

        for (int i = 0; i < 3; ++i)
        {

            g_image_world_position[i] = g_head_position[i];
        }
        g_image_world_position_locked = true;
    }
}

void vr_session_set_panel(bool visible, const float position[3], const float orientation_xyzw[4],
                          float width_m, float height_m)
{

    g_panel_visible = visible;
    if (position)
    {

        g_panel_pose.position = {position[0], position[1], position[2]};
    }
    if (orientation_xyzw)
    {

        g_panel_pose.orientation = {orientation_xyzw[0], orientation_xyzw[1],
                                    orientation_xyzw[2], orientation_xyzw[3]};
    }
    if (width_m > 0.0f && height_m > 0.0f)
    {

        g_panel_size = {width_m, height_m};
    }
}

void vr_session_set_keyboard(bool visible, const float position[3], const float orientation_xyzw[4],
                             float width_m, float height_m)
{

    g_keyboard_visible = visible;
    if (position)
    {

        g_keyboard_pose.position = {position[0], position[1], position[2]};
    }
    if (orientation_xyzw)
    {

        g_keyboard_pose.orientation = {orientation_xyzw[0], orientation_xyzw[1],
                                       orientation_xyzw[2], orientation_xyzw[3]};
    }
    if (width_m > 0.0f && height_m > 0.0f)
    {

        g_keyboard_size = {width_m, height_m};
    }
}

void vr_session_render_frame(unsigned int source_texture,
                             int source_width,
                             int source_height,
                             const VideoFormat& format,
                             bool image_source)
{

    if (g_instance == XR_NULL_HANDLE)
    {

        return;
    }

    process_events();
    if (!g_session_running)
    {

        return;
    }

    collect_gpu_timing_results();

    const bool has_media_source = source_texture != 0 && source_width > 0 && source_height > 0;
    const bool steamvr_background_available = !g_alpha_blend_enabled && load_steamvr_background_texture();
    const bool steamvr_background_active = !has_media_source && steamvr_background_available;
    const unsigned int media_environment_background_texture =
        has_media_source && steamvr_background_available &&
        (image_source || format.projection == VrProjection::Perspective)
            ? g_steamvr_background_texture : 0;
    const unsigned int render_texture = steamvr_background_active
        ? g_steamvr_background_texture : source_texture;
    const int render_width = steamvr_background_active
        ? g_steamvr_background_width : source_width;
    const int render_height = steamvr_background_active
        ? g_steamvr_background_height : source_height;
    VideoFormat render_format = format;
    if (steamvr_background_active)
    {
        render_format.projection = VrProjection::Equirectangular;
        render_format.stereo = VrStereo::Mono;
        render_format.aspect = VrAspect::Auto;
        render_format.fov_degrees = 360;
        render_format.pixel_aspect_ratio = 1.0;
        render_format.stereo_horizontal_offset = 0.0;
        render_format.stereo_swap_eyes = false;
    }

    XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frame_state{XR_TYPE_FRAME_STATE};

    const auto wait_frame_start = std::chrono::steady_clock::now();
    const XrResult wait_frame_result = xrWaitFrame(g_session, &wait_info, &frame_state);

    g_xr_wait_cpu_stats.add(std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - wait_frame_start).count());
    if (!xr_ok(wait_frame_result, "xrWaitFrame"))
    {

        return;
    }
    
    XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    
    if (!xr_ok(xrBeginFrame(g_session, &begin_info), "xrBeginFrame"))
    {

        return;
    }

    g_head_pose_valid = false;

    if (g_view_space != XR_NULL_HANDLE)
    {

        XrSpaceLocation head_location{XR_TYPE_SPACE_LOCATION};

        if (XR_SUCCEEDED(xrLocateSpace(g_view_space, g_space, frame_state.predictedDisplayTime, &head_location)) &&
            (head_location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0 &&
            (head_location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0)
        {

            g_head_position[0] = head_location.pose.position.x;
            g_head_position[1] = head_location.pose.position.y;
            g_head_position[2] = head_location.pose.position.z;
            g_head_orientation[0] = head_location.pose.orientation.x;
            g_head_orientation[1] = head_location.pose.orientation.y;
            g_head_orientation[2] = head_location.pose.orientation.z;
            g_head_orientation[3] = head_location.pose.orientation.w;
            g_head_pose_valid = true;
        }
    }

    sample_controller_actions(frame_state.predictedDisplayTime);
    vr_controller_models_update(g_space, frame_state.predictedDisplayTime,
                                g_controller_actions_synced);

    std::array<XrCompositionLayerProjectionView, 2> projection_views = {};
    bool have_projection_layer = false;

    if (frame_state.shouldRender &&
        (has_media_source || steamvr_background_active || g_alpha_blend_enabled ||
         g_manual_control_scene_active || g_manual_cylinder_visible ||
         g_panel_visible || g_keyboard_visible))
    {

        XrViewState view_state{XR_TYPE_VIEW_STATE};
        XrViewLocateInfo locate_info{XR_TYPE_VIEW_LOCATE_INFO};

        locate_info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate_info.displayTime = frame_state.predictedDisplayTime;
        locate_info.space = g_space;

        std::array<XrView, 2> views = {
            XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}
        };
        uint32_t view_count = 0;
        const XrResult locate_result = xrLocateViews(g_session, &locate_info, &view_state,
                                                      static_cast<uint32_t>(views.size()),
                                                      &view_count, views.data());
        if (XR_SUCCEEDED(locate_result) && view_count == 2 &&
            (view_state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0 &&
            (view_state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0)
        {

            GLint previous_read_framebuffer = 0;
            GLint previous_draw_framebuffer = 0;

            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);

            bool render_ok = true;

            for (uint32_t eye_index = 0; eye_index < 2; ++eye_index)
            {

                const auto eye_cpu_start = std::chrono::steady_clock::now();
                const bool eye_rendered = render_eye(eye_index, views[eye_index], render_texture,
                                                     render_width, render_height, render_format,
                                                     image_source, steamvr_background_active,
                                                     media_environment_background_texture);
                g_eye_cpu_stats[eye_index].add(std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - eye_cpu_start).count());
                if (!eye_rendered)
                {

                    render_ok = false;
                    break;
                }

                XrCompositionLayerProjectionView& projection_view = projection_views[eye_index];

                projection_view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                projection_view.pose = views[eye_index].pose;
                projection_view.fov = views[eye_index].fov;
                projection_view.subImage.swapchain = g_eyes[eye_index].handle;
                projection_view.subImage.imageRect.offset = {0, 0};
                projection_view.subImage.imageRect.extent = {
                    g_eyes[eye_index].width,
                    g_eyes[eye_index].height
                };
                projection_view.subImage.imageArrayIndex = 0;
            }

            g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
            g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
            have_projection_layer = render_ok;
        }
        else if (XR_FAILED(locate_result))
        {

            xr_ok(locate_result, "xrLocateViews");
        }
    }

    XrCompositionLayerProjection projection_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};

    if (g_alpha_blend_enabled)
    {

        projection_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    }

    projection_layer.space = g_space;
    projection_layer.viewCount = static_cast<uint32_t>(projection_views.size());
    projection_layer.views = projection_views.data();

    const XrCompositionLayerBaseHeader* layers[6] = {};
    uint32_t layer_count = 0;
    if (have_projection_layer)
    {

        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection_layer);
    }

    const bool panel_in_projection = controller_models_should_render() &&
        g_panel_projection_texture_valid;
    const bool keyboard_in_projection = controller_models_should_render() &&
        g_keyboard_projection_texture_valid;
    XrCompositionLayerQuad panel_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (frame_state.shouldRender && !panel_in_projection && g_panel_visible &&
        g_panel_has_image && !g_panel_acquired && g_panel.handle != XR_NULL_HANDLE)
    {

        panel_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        panel_layer.space = g_space;
        panel_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        panel_layer.subImage.swapchain = g_panel.handle;
        panel_layer.subImage.imageRect.offset = {0, 0};
        panel_layer.subImage.imageRect.extent = {g_panel.width, g_panel.height};
        panel_layer.subImage.imageArrayIndex = 0;
        panel_layer.pose = g_panel_pose;
        panel_layer.size = g_panel_size;
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&panel_layer);
    }

    XrCompositionLayerQuad keyboard_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (frame_state.shouldRender && !keyboard_in_projection && g_keyboard_visible &&
        g_keyboard_has_image && !g_keyboard_acquired && g_keyboard.handle != XR_NULL_HANDLE)
    {

        keyboard_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        keyboard_layer.space = g_space;
        keyboard_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        keyboard_layer.subImage.swapchain = g_keyboard.handle;
        keyboard_layer.subImage.imageRect.offset = {0, 0};
        keyboard_layer.subImage.imageRect.extent = {g_keyboard.width, g_keyboard.height};
        keyboard_layer.subImage.imageArrayIndex = 0;
        keyboard_layer.pose = g_keyboard_pose;
        keyboard_layer.size = g_keyboard_size;
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&keyboard_layer);
    }

    XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};

    end_info.displayTime = frame_state.predictedDisplayTime;
    end_info.environmentBlendMode = g_blend_mode;
    end_info.layerCount = layer_count;
    end_info.layers = layer_count > 0 ? layers : nullptr;

    const auto end_frame_start = std::chrono::steady_clock::now();
    const XrResult end_frame_result = xrEndFrame(g_session, &end_info);

    g_xr_end_cpu_stats.add(std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - end_frame_start).count());
    xr_ok(end_frame_result, "xrEndFrame");

    g_gpu_timing_cursor = (g_gpu_timing_cursor + 1) % kGpuTimingSlotCount;
    report_frame_timing();
}

#else

bool vr_session_initialize(void)
{

    return false;
}

void vr_session_shutdown(void)
{
}

bool vr_session_is_initialized(void)
{

    return false;
}

bool vr_session_is_running(void)
{

    return false;
}

bool vr_session_alpha_blend_available(void)
{

    return false;
}

bool vr_session_alpha_blend_enabled(void)
{

    return false;
}

bool vr_session_set_alpha_blend_enabled(bool)
{

    return false;
}

bool vr_session_get_recommended_eye_size(int*, int*)
{

    return false;
}

const char* vr_session_status(void)
{

    return "OpenXR headset output is currently available only on Windows.";
}

void vr_session_get_input_state(VrSessionInputState* state)
{

    if (state) *state = {};
}

bool vr_session_consume_panel_toggle(void)
{

    return false;
}

bool vr_session_consume_pause(void)
{

    return false;
}

bool vr_session_consume_zoom_reset(void)
{

    return false;
}

bool vr_session_get_head_pose(float*, float*)
{

    return false;
}

bool vr_session_get_panel_pose(float*, float*)
{
    return false;
}

float vr_session_get_panel_scale(void)
{

    return 1.0f;
}

void vr_session_render_frame(unsigned int, int, int, const VideoFormat&, bool)
{
}

bool vr_session_panel_begin(int, int)
{

    return false;
}

void vr_session_panel_end(void)
{
}

void vr_session_set_panel(bool, const float*, const float*, float, float)
{
}

bool vr_session_keyboard_begin(int, int)
{

    return false;
}

void vr_session_keyboard_end(void)
{
}

void vr_session_set_keyboard(bool, const float*, const float*, float, float)
{
}

void vr_session_set_video_view(float, float, float)
{
}

void vr_session_set_image_zoom(float)
{
}

void vr_session_set_flat_perspective_world_orientation(const float*, bool)
{
}

void vr_session_set_manual_control_scene_active(bool)
{
}

void vr_session_set_manual_control_hand(int)
{
}

void vr_session_set_manual_control_cylinder(bool, const float*, const float*)
{
}

#endif
