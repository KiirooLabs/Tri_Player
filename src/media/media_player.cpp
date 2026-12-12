/*
 * Tri_Player - Media playback and decoded video frames.
 *
 * Wraps the optional libmpv backend for opening and controlling media, audio
 * output selection, video decoding/rendering, and delivery of source frames
 * to the desktop/VR renderers and device-analysis pipeline.
 *
 * Notes:
 * - OpenGL rendering and GPU readback requests must run on the graphics
 *   context thread; completed asynchronous readbacks can be consumed later.
 * - The libmpv implementation is enabled through the CMake build option.
 */
#include "media/media_player.h"
#include "ai/depth_inference.h"
#include "media/thumbnail_video_analysis.h"
#include "media/video_format.h"
#include "media/vr_preview.h"
#include "media/vr_session.h"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <mutex>
#include <limits>
#include <utility>
#include <vector>

#ifdef TRI_PLAYER_HAS_LIBMPV

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#define NOMINMAX
#include <windows.h>
#include <GL/gl.h>

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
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
#ifndef GL_COLOR_BUFFER_BIT
#define GL_COLOR_BUFFER_BIT 0x00004000
#endif
#ifndef GL_MAX_TEXTURE_SIZE
#define GL_MAX_TEXTURE_SIZE 0x0D33
#endif

#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_PIXEL_PACK_BUFFER_BINDING
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ 0x88E1
#endif
#ifndef GL_READ_ONLY
#define GL_READ_ONLY 0x88B8
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#endif
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#endif
#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#endif
#ifndef GL_TIMEOUT_EXPIRED
#define GL_TIMEOUT_EXPIRED 0x911B
#endif
#ifndef GL_CONDITION_SATISFIED
#define GL_CONDITION_SATISFIED 0x911C
#endif
#ifndef GL_WAIT_FAILED
#define GL_WAIT_FAILED 0x911D
#endif

namespace
{


    struct OpenGlFunctions
    {

        using GenFramebuffers = void(APIENTRY*)(GLsizei, GLuint*);
        using BindFramebuffer = void(APIENTRY*)(GLenum, GLuint);
        using FramebufferTexture2D = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
        using CheckFramebufferStatus = GLenum(APIENTRY*)(GLenum);
        using DeleteFramebuffers = void(APIENTRY*)(GLsizei, const GLuint*);
        using BlitFramebuffer = void(APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
        using GlSyncHandle = void*;
        using GenBuffers = void(APIENTRY*)(GLsizei, GLuint*);
        using DeleteBuffers = void(APIENTRY*)(GLsizei, const GLuint*);
        using BindBuffer = void(APIENTRY*)(GLenum, GLuint);
        using BufferData = void(APIENTRY*)(GLenum, ptrdiff_t, const void*, GLenum);
        using MapBufferRange = void*(APIENTRY*)(GLenum, ptrdiff_t, ptrdiff_t, GLbitfield);
        using MapBuffer = void*(APIENTRY*)(GLenum, GLenum);
        using UnmapBuffer = GLboolean(APIENTRY*)(GLenum);
        using FenceSync = GlSyncHandle(APIENTRY*)(GLenum, GLbitfield);
        using ClientWaitSync = GLenum(APIENTRY*)(GlSyncHandle, GLbitfield, unsigned long long);
        using DeleteSync = void(APIENTRY*)(GlSyncHandle);

        GenFramebuffers gen_framebuffers = nullptr;
        BindFramebuffer bind_framebuffer = nullptr;
        FramebufferTexture2D framebuffer_texture_2d = nullptr;
        CheckFramebufferStatus check_framebuffer_status = nullptr;
        DeleteFramebuffers delete_framebuffers = nullptr;
        BlitFramebuffer blit_framebuffer = nullptr;

        GenBuffers gen_buffers = nullptr;
        DeleteBuffers delete_buffers = nullptr;
        BindBuffer bind_buffer = nullptr;
        BufferData buffer_data = nullptr;
        MapBufferRange map_buffer_range = nullptr;
        MapBuffer map_buffer = nullptr;
        UnmapBuffer unmap_buffer = nullptr;
        FenceSync fence_sync = nullptr;
        ClientWaitSync client_wait_sync = nullptr;
        DeleteSync delete_sync = nullptr;
    };

    mpv_handle* g_mpv = nullptr;
    mpv_render_context* g_render_context = nullptr;
    MediaPlayerState g_state;
    MediaPlayerState g_state_snapshot;
    uint64_t g_control_revision = 0;
    std::mutex g_state_snapshot_mutex;
    OpenGlFunctions g_gl;
    GLuint g_framebuffer = 0;
    GLuint g_video_texture = 0;
    GLuint g_analysis_framebuffer = 0;
    GLuint g_analysis_texture = 0;
    GLuint g_projection_framebuffer = 0;
    GLuint g_projection_texture = 0;
    int g_projection_target_width = 0;
    int g_projection_target_height = 0;
    int g_texture_width = 0;
    int g_texture_height = 0;
    std::chrono::steady_clock::time_point g_last_telemetry_log = {};
    std::chrono::steady_clock::time_point g_render_stats_start = {};
    unsigned long long g_render_count = 0;
    double g_render_total_ms = 0.0;
    double g_render_max_ms = 0.0;
    unsigned long long g_render_slow_count = 0;
    std::chrono::steady_clock::time_point g_analysis_stats_start = {};
    unsigned long long g_analysis_count = 0;
    double g_analysis_total_ms = 0.0;
    double g_analysis_max_ms = 0.0;
    int g_analysis_target_width = 0;
    int g_analysis_target_height = 0;
    char g_telemetry_hwdec[80] = "n/a";
    char g_telemetry_decoder_drops[80] = "n/a";
    char g_telemetry_vo_drops[80] = "n/a";
    char g_telemetry_estimated_fps[80] = "n/a";
    char g_telemetry_pixfmt[40] = "n/a";
    char g_telemetry_hw_pixfmt[40] = "n/a";
    char g_telemetry_vo_delayed[40] = "n/a";
    char g_telemetry_mistimed[40] = "n/a";
    double g_telemetry_bitrate_mbps = -1.0;
    double g_telemetry_cache_secs = -1.0;
    bool g_block_for_target_time = false;
    bool g_render_on_update = true;

    std::string g_requested_hwdec = "auto";

    int g_mpv_log_lines = 0;
    constexpr int kMpvLogLineCap = 150;
    bool g_hwdec_warned = false;

    int g_resync_outstanding = 0;
    std::chrono::steady_clock::time_point g_resync_start = {};
    std::atomic<bool> g_render_update_pending{true};
    bool g_force_next_render = true;
    bool g_rendered_since_swap = false;
    bool g_report_every_swap = true;
    int g_subtitle_stereo_hint_applied = -1;
    std::chrono::steady_clock::time_point g_subtitle_stereo_hint_retry_after = {};
    unsigned long long g_render_skip_count = 0;
    std::chrono::steady_clock::time_point g_last_render_time = {};
    constexpr std::chrono::milliseconds kRenderSafetyInterval(500);

    bool g_vr_preview_enabled = false;
    bool g_vr_preview_suppressed = false;
    float g_vr_preview_yaw = 0.0f;
    float g_vr_preview_pitch = 0.0f;
    float g_vr_preview_camera_fov = 90.0f;

    void on_mpv_render_update(void*)
    {

        g_render_update_pending.store(true, std::memory_order_release);
    }

    constexpr int kAnalysisPboCount = 3;

    struct AnalysisPboSlot
    {

        GLuint pbo = 0;
        OpenGlFunctions::GlSyncHandle fence = nullptr;
        bool in_flight = false;
        unsigned long long sequence = 0;
        MediaAnalysisFrameTag tag = {};
        std::chrono::steady_clock::time_point queued_at = {};
    };

    AnalysisPboSlot g_analysis_slots[kAnalysisPboCount];
    int g_analysis_pbo_width = 0;
    int g_analysis_pbo_height = 0;
    unsigned long long g_analysis_sequence = 0;
    bool g_async_readback_supported = false;
    bool g_async_readback_failed = false;

    std::chrono::steady_clock::time_point g_async_stats_start = {};

    constexpr int kProjectionFrameMaxDimension = 256;
    constexpr unsigned int kProjectionFrameMaxDistinctSamples = 5;
    constexpr unsigned int kProjectionFrameMaxAttempts = 80;
    constexpr double kProjectionFrameSampleIntervalSeconds = 1.5;
    constexpr double kProjectionFrameSeekResetSeconds = 4.5;

    struct ProjectionHintTotals
    {

        unsigned int valid_frames = 0;
        unsigned int equirectangular_360_frames = 0;
        unsigned int fisheye_frames = 0;
        unsigned int no_360_wrap_frames = 0;
        unsigned int ambiguous_frames = 0;
        unsigned int insufficient_frames = 0;
        double wrap_score_sum = 0.0;
        double seam_error_sum = 0.0;
        double fisheye_score_sum = 0.0;
    };

    struct ProjectionFrameSequenceState
    {

        ThumbnailVideoFrameFingerprint previous_fingerprint;
        ProjectionHintTotals mono;
        ProjectionHintTotals side_by_side;
        ProjectionHintTotals top_bottom;
        double last_capture_position = -1.0;
        double last_observed_position = -1.0;
        double last_difference = 0.0;
        float last_changed_fraction = 0.0f;
        unsigned int attempts = 0;
        unsigned int distinct_samples = 0;
        unsigned int similar_samples = 0;
        unsigned int low_content_samples = 0;
        bool has_previous_fingerprint = false;
    };

    ProjectionFrameSequenceState g_projection_sequence;

    unsigned long long g_async_queued = 0;
    unsigned long long g_async_harvested = 0;
    unsigned long long g_async_busy_skips = 0;
    unsigned long long g_async_superseded = 0;
    unsigned long long g_async_discarded = 0;

    double g_async_queue_total_ms = 0.0;
    double g_async_queue_max_ms = 0.0;
    double g_async_map_total_ms = 0.0;
    double g_async_map_max_ms = 0.0;
    double g_async_latency_total_ms = 0.0;
    double g_async_latency_max_ms = 0.0;

    void publish_state_snapshot(void)
    {

        std::lock_guard<std::mutex> lock(g_state_snapshot_mutex);
        g_state_snapshot = g_state;
    }

    void sync_subtitle_stereo_hint(void)
    {

        if (!g_mpv || !g_state.loaded || g_state.video_width <= 0 || g_state.video_height <= 0)
        {

            return;
        }

        const VideoFormat format = video_format_get();
        int desired_mode = 0;
        const char* stereo_in = "mono";
        if (format.stereo == VrStereo::SideBySide)
        {

            desired_mode = 1;
            stereo_in = "sbs2l";
        }
        else if (format.stereo == VrStereo::TopBottom)
        {

            desired_mode = 2;
            stereo_in = "ab2l";
        }

        if (desired_mode == g_subtitle_stereo_hint_applied) return;

        const auto now = std::chrono::steady_clock::now();
        if (now < g_subtitle_stereo_hint_retry_after) return;

        const std::string filter =
            std::string("@tri_player_subtitle_stereo:format:stereo-in=") + stereo_in;
        const char* command[] = {"vf", "add", filter.c_str(), nullptr};
        const int result = mpv_command(g_mpv, command);
        if (result < 0)
        {

            app_log("media", "Could not set MPV subtitle stereo layout to %s: %s",
                    stereo_in, mpv_error_string(result));
            g_subtitle_stereo_hint_retry_after = now + std::chrono::seconds(1);
            return;
        }

        g_subtitle_stereo_hint_applied = desired_mode;
        g_subtitle_stereo_hint_retry_after = {};
        g_force_next_render = true;
        app_log("media", "MPV subtitle stereo layout set to %s", stereo_in);
    }

    std::string env_string(const char* name, const char* fallback)
    {

        char buffer[64] = {};
        const DWORD length = GetEnvironmentVariableA(name, buffer, static_cast<DWORD>(sizeof(buffer)));
        
        if (length == 0 || length >= sizeof(buffer))
        {


            return fallback;
        }

        return std::string(buffer, length);
    }

    void set_error(const char* message)
    {

        std::snprintf(g_state.error, sizeof(g_state.error), "%s", message ? message : "Unknown media error.");
    }

    void set_mpv_error(const char* operation, int error)
    {

        std::snprintf(g_state.error, sizeof(g_state.error), "%s: %s",
                    operation, mpv_error_string(error));
    }

    void* get_gl_proc_address(void*, const char* name)
    {

        return reinterpret_cast<void*>(glfwGetProcAddress(name));
    }

    bool load_opengl_functions(void)
    {

        g_gl.gen_framebuffers = reinterpret_cast<OpenGlFunctions::GenFramebuffers>(glfwGetProcAddress("glGenFramebuffers"));
        g_gl.bind_framebuffer = reinterpret_cast<OpenGlFunctions::BindFramebuffer>(glfwGetProcAddress("glBindFramebuffer"));
        g_gl.framebuffer_texture_2d = reinterpret_cast<OpenGlFunctions::FramebufferTexture2D>(glfwGetProcAddress("glFramebufferTexture2D"));
        g_gl.check_framebuffer_status = reinterpret_cast<OpenGlFunctions::CheckFramebufferStatus>(glfwGetProcAddress("glCheckFramebufferStatus"));
        g_gl.delete_framebuffers = reinterpret_cast<OpenGlFunctions::DeleteFramebuffers>(glfwGetProcAddress("glDeleteFramebuffers"));
        g_gl.blit_framebuffer = reinterpret_cast<OpenGlFunctions::BlitFramebuffer>(glfwGetProcAddress("glBlitFramebuffer"));

        g_gl.gen_buffers = reinterpret_cast<OpenGlFunctions::GenBuffers>(glfwGetProcAddress("glGenBuffers"));
        g_gl.delete_buffers = reinterpret_cast<OpenGlFunctions::DeleteBuffers>(glfwGetProcAddress("glDeleteBuffers"));
        g_gl.bind_buffer = reinterpret_cast<OpenGlFunctions::BindBuffer>(glfwGetProcAddress("glBindBuffer"));
        g_gl.buffer_data = reinterpret_cast<OpenGlFunctions::BufferData>(glfwGetProcAddress("glBufferData"));
        g_gl.map_buffer_range = reinterpret_cast<OpenGlFunctions::MapBufferRange>(glfwGetProcAddress("glMapBufferRange"));
        g_gl.map_buffer = reinterpret_cast<OpenGlFunctions::MapBuffer>(glfwGetProcAddress("glMapBuffer"));
        g_gl.unmap_buffer = reinterpret_cast<OpenGlFunctions::UnmapBuffer>(glfwGetProcAddress("glUnmapBuffer"));
        g_gl.fence_sync = reinterpret_cast<OpenGlFunctions::FenceSync>(glfwGetProcAddress("glFenceSync"));
        g_gl.client_wait_sync = reinterpret_cast<OpenGlFunctions::ClientWaitSync>(glfwGetProcAddress("glClientWaitSync"));
        g_gl.delete_sync = reinterpret_cast<OpenGlFunctions::DeleteSync>(glfwGetProcAddress("glDeleteSync"));

        g_async_readback_supported =
            g_gl.blit_framebuffer && g_gl.gen_buffers && g_gl.delete_buffers && g_gl.bind_buffer &&
            g_gl.buffer_data && g_gl.unmap_buffer &&
            (g_gl.map_buffer_range || g_gl.map_buffer) &&
            g_gl.fence_sync && g_gl.client_wait_sync && g_gl.delete_sync;
        g_async_readback_failed = false;
        app_log("media", "analysis readback mode: %s",
                g_async_readback_supported ? "async (PBO ring + fences)" : "synchronous (PBO/sync entry points missing)");

        return g_gl.gen_framebuffers && g_gl.bind_framebuffer &&
            g_gl.framebuffer_texture_2d && g_gl.check_framebuffer_status &&
            g_gl.delete_framebuffers;
    }

    bool create_render_target(int width, int height)
    {

        if (width <= 0 || height <= 0)
        {

            return false;
        }

        if (g_video_texture != 0 && g_texture_width == width && g_texture_height == height)
        {

            return true;
        }

        if (g_video_texture != 0)
        {

            glDeleteTextures(1, &g_video_texture);
            g_video_texture = 0;
            g_state.video_texture = 0;
        }

        if (g_framebuffer != 0)
        {

            g_gl.delete_framebuffers(1, &g_framebuffer);
            g_framebuffer = 0;
        }

        glGenTextures(1, &g_video_texture);
        glBindTexture(GL_TEXTURE_2D, g_video_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        g_gl.gen_framebuffers(1, &g_framebuffer);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
        g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                    GL_TEXTURE_2D, g_video_texture, 0);
        const GLenum framebuffer_status = g_gl.check_framebuffer_status(GL_FRAMEBUFFER);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, 0);

        if (framebuffer_status != GL_FRAMEBUFFER_COMPLETE)
        {

            set_error("Could not create the OpenGL video framebuffer.");
            glDeleteTextures(1, &g_video_texture);
            g_gl.delete_framebuffers(1, &g_framebuffer);
            g_video_texture = 0;
            g_framebuffer = 0;
            return false;
        }

        g_texture_width = width;
        g_texture_height = height;
        g_state.video_texture = g_video_texture;
        return true;
    }

    struct AnalysisRect
    {
        int x0 = 0;
        int y0 = 0;
        int x1 = 0;
        int y1 = 0;
    };

    AnalysisRect analysis_source_rect(void)
    {

        const VideoFormat format = video_format_get();
        const int analysis_width = g_state.video_display_width > 0
            ? g_state.video_display_width : g_state.video_width;
        const int analysis_height = g_state.video_display_height > 0
            ? g_state.video_display_height : g_state.video_height;
        const PixelRect pixels = video_format_analysis_rect(format, analysis_width, analysis_height,
                                                            g_texture_width, g_texture_height);
        AnalysisRect rect;
        rect.x0 = pixels.x0;
        rect.y0 = pixels.y0;
        rect.x1 = pixels.x1;
        rect.y1 = pixels.y1;

        if (format.stereo != VrStereo::Mono)
        {

            static AnalysisRect last_logged;
            
            if (rect.x0 != last_logged.x0 || rect.y0 != last_logged.y0 ||
                rect.x1 != last_logged.x1 || rect.y1 != last_logged.y1)
            {

                app_log("media", "analysis region: x %d..%d y %d..%d of %dx%d render target (%s, left eye)",
                        rect.x0, rect.x1, rect.y0, rect.y1, g_texture_width, g_texture_height,
                        video_format_stereo_name(format.stereo));
                last_logged = rect;
            }
        }

        return rect;
    }

    bool ensure_analysis_target(int width, int height)
    {

        if (g_analysis_framebuffer && g_analysis_texture &&
            g_analysis_target_width == width && g_analysis_target_height == height)
        {

            return true;
        }

        if (g_analysis_framebuffer)
        {

            g_gl.delete_framebuffers(1, &g_analysis_framebuffer);
            g_analysis_framebuffer = 0;
        }
        if (g_analysis_texture)
        {

            glDeleteTextures(1, &g_analysis_texture);
            g_analysis_texture = 0;
        }

        g_analysis_target_width = 0;
        g_analysis_target_height = 0;

        glGenTextures(1, &g_analysis_texture);
        glBindTexture(GL_TEXTURE_2D, g_analysis_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                    GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        GLint previous_framebuffer = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_framebuffer);
        g_gl.gen_framebuffers(1, &g_analysis_framebuffer);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_analysis_framebuffer);
        g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                    GL_TEXTURE_2D, g_analysis_texture, 0);
        const GLenum status = g_gl.check_framebuffer_status(GL_FRAMEBUFFER);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {

            glDeleteTextures(1, &g_analysis_texture);
            g_gl.delete_framebuffers(1, &g_analysis_framebuffer);
            g_analysis_texture = 0;
            g_analysis_framebuffer = 0;
            return false;
        }

        g_analysis_target_width = width;
        g_analysis_target_height = height;

        return true;
    }

    bool ensure_projection_target(int width, int height)
    {

        if (!g_gl.gen_framebuffers || !g_gl.bind_framebuffer ||
            !g_gl.framebuffer_texture_2d || !g_gl.check_framebuffer_status ||
            !g_gl.delete_framebuffers)
        {

            return false;
        }

        if (g_projection_framebuffer && g_projection_texture &&
            g_projection_target_width == width && g_projection_target_height == height)
        {

            return true;
        }

        if (g_projection_framebuffer && g_gl.delete_framebuffers)
        {

            g_gl.delete_framebuffers(1, &g_projection_framebuffer);
            g_projection_framebuffer = 0;
        }
        if (g_projection_texture)
        {

            glDeleteTextures(1, &g_projection_texture);
            g_projection_texture = 0;
        }

        g_projection_target_width = 0;
        g_projection_target_height = 0;
        GLint previous_texture = 0;
        GLint previous_read = 0;
        GLint previous_draw = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);
        glGenTextures(1, &g_projection_texture);
        if (!g_projection_texture)
        {

            return false;
        }
        glBindTexture(GL_TEXTURE_2D, g_projection_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));

        g_gl.gen_framebuffers(1, &g_projection_framebuffer);
        if (!g_projection_framebuffer)
        {

            glDeleteTextures(1, &g_projection_texture);
            g_projection_texture = 0;
            return false;
        }
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_projection_framebuffer);
        g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                    GL_TEXTURE_2D, g_projection_texture, 0);
        const GLenum status = g_gl.check_framebuffer_status(GL_FRAMEBUFFER);
        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {

            glDeleteTextures(1, &g_projection_texture);
            g_gl.delete_framebuffers(1, &g_projection_framebuffer);
            g_projection_texture = 0;
            g_projection_framebuffer = 0;
            return false;
        }

        g_projection_target_width = width;
        g_projection_target_height = height;
        return true;
    }

    void destroy_projection_target(void)
    {

        if (g_projection_framebuffer && g_gl.delete_framebuffers)
        {

            g_gl.delete_framebuffers(1, &g_projection_framebuffer);
            g_projection_framebuffer = 0;
        }
        if (g_projection_texture)
        {

            glDeleteTextures(1, &g_projection_texture);
            g_projection_texture = 0;
        }
        g_projection_target_width = 0;
        g_projection_target_height = 0;
    }

    void reset_projection_frame_sequence(void)
    {

        g_projection_sequence = {};
    }

    void accumulate_projection_hint(ProjectionHintTotals& totals,
                                    const ThumbnailProjectionEvidence& evidence)
    {

        if (!evidence.valid)
        {

            return;
        }

        ++totals.valid_frames;
        totals.wrap_score_sum += evidence.wrap_score;
        totals.seam_error_sum += evidence.wrap_gradient_ratio;
        totals.fisheye_score_sum += evidence.fisheye_circle_score;
        switch (evidence.hint)
        {

            case ThumbnailProjectionHint::Equirectangular360Like:
                ++totals.equirectangular_360_frames;
                break;
            case ThumbnailProjectionHint::FisheyeLike:
                ++totals.fisheye_frames;
                break;
            case ThumbnailProjectionHint::No360WrapEvidence:
                ++totals.no_360_wrap_frames;
                break;
            case ThumbnailProjectionHint::Ambiguous:
                ++totals.ambiguous_frames;
                break;
            case ThumbnailProjectionHint::InsufficientDetail:
                ++totals.insufficient_frames;
                break;
        }
    }


    ThumbnailProjectionHint projection_sequence_result(const ProjectionHintTotals& totals,
                                                        unsigned int distinct_samples)
    {

        if (distinct_samples < 5 || totals.valid_frames < 5)
        {

            return ThumbnailProjectionHint::InsufficientDetail;
        }

        const unsigned int majority = totals.valid_frames / 2 + 1;
        if (totals.equirectangular_360_frames >= majority)
        {

            return ThumbnailProjectionHint::Equirectangular360Like;
        }
        if (totals.fisheye_frames >= majority)
        {

            return ThumbnailProjectionHint::FisheyeLike;
        }
        if (totals.no_360_wrap_frames >= majority)
        {

            return ThumbnailProjectionHint::No360WrapEvidence;
        }

        return ThumbnailProjectionHint::Ambiguous;
    }

    const char* projection_sequence_hint(const ProjectionHintTotals& totals,
                                         unsigned int distinct_samples)
    {

        switch (projection_sequence_result(totals, distinct_samples))
        {

            case ThumbnailProjectionHint::Equirectangular360Like: return "consistent-360-like";
            case ThumbnailProjectionHint::FisheyeLike: return "consistent-fisheye-like";
            case ThumbnailProjectionHint::No360WrapEvidence: return "consistent-no-360-wrap-evidence";
            case ThumbnailProjectionHint::Ambiguous: return "mixed-or-ambiguous";
            case ThumbnailProjectionHint::InsufficientDetail: return "collecting";
        }

        return "mixed-or-ambiguous";
    }

    void log_projection_hint_totals(const char* name, const ProjectionHintTotals& totals,
                                    unsigned int distinct_samples)
    {

        const double denominator = totals.valid_frames > 0 ? totals.valid_frames : 1.0;
        app_log("projection-sequence-evidence",
                "%s valid=%u votes360=%u votes_fisheye=%u votes_no360=%u ambiguous=%u insufficient=%u avg_wrap=%.3f avg_seam_err=%.3f avg_fish=%.3f sequence_hint=%s",
                name, totals.valid_frames, totals.equirectangular_360_frames,
                totals.fisheye_frames, totals.no_360_wrap_frames, totals.ambiguous_frames,
                totals.insufficient_frames, totals.wrap_score_sum / denominator,
                totals.seam_error_sum / denominator, totals.fisheye_score_sum / denominator,
                projection_sequence_hint(totals, distinct_samples));
    }

    void log_projection_sequence_summary(void)
    {

        const VideoFormat format = video_format_get();
        const ProjectionHintTotals* selected = &g_projection_sequence.mono;
        if (format.stereo == VrStereo::SideBySide)
        {

            selected = &g_projection_sequence.side_by_side;
        }
        else if (format.stereo == VrStereo::TopBottom)
        {

            selected = &g_projection_sequence.top_bottom;
        }

        const char* status = "collecting";
        if (g_projection_sequence.distinct_samples >= kProjectionFrameMaxDistinctSamples)
        {

            status = "sampling-complete";
        }
        else if (g_projection_sequence.attempts >= kProjectionFrameMaxAttempts)
        {

            status = "sampling-incomplete";
        }
        app_log("projection-sequence",
                "file=\"%s\" status=%s attempts=%u distinct=%u similar=%u low_content=%u active_stereo=\"%s\" active_hint=%s last_diff=%.2f changed=%.3f",
                g_state.file_name, status,
                g_projection_sequence.attempts, g_projection_sequence.distinct_samples,
                g_projection_sequence.similar_samples, g_projection_sequence.low_content_samples,
                video_format_stereo_name(format.stereo),
                projection_sequence_hint(*selected, g_projection_sequence.distinct_samples),
                g_projection_sequence.last_difference, g_projection_sequence.last_changed_fraction);
        const ThumbnailProjectionHint selected_hint =
            projection_sequence_result(*selected, g_projection_sequence.distinct_samples);
        if (g_projection_sequence.distinct_samples >= 5)
        {

            video_format_set_projection_sequence_hint(g_state.file_name, format.stereo,
                                                       selected_hint,
                                                       g_projection_sequence.distinct_samples);
        }
        log_projection_hint_totals("mono", g_projection_sequence.mono,
                                   g_projection_sequence.distinct_samples);
        log_projection_hint_totals("sbs", g_projection_sequence.side_by_side,
                                   g_projection_sequence.distinct_samples);
        log_projection_hint_totals("top-bottom", g_projection_sequence.top_bottom,
                                   g_projection_sequence.distinct_samples);
    }

    void sample_projection_frame_if_due(void)
    {

        if (!g_state.loaded || !g_framebuffer || g_texture_width <= 0 || g_texture_height <= 0 ||
            g_state.video_width <= 0 || g_state.video_height <= 0)
        {

            return;
        }

        if (g_projection_sequence.last_observed_position >= 0.0)
        {

            const double position_delta = g_state.position_seconds -
                                          g_projection_sequence.last_observed_position;
            if (position_delta < -0.5 || position_delta > kProjectionFrameSeekResetSeconds)
            {

                const char* direction = position_delta < 0.0 ? "backward" : "forward";
                app_log("projection-sequence",
                        "file=\"%s\" reset=%s-seek from=%.2f to=%.2f delta=%.2f",
                        g_state.file_name, direction, g_projection_sequence.last_observed_position,
                        g_state.position_seconds, position_delta);
                reset_projection_frame_sequence();
            }
        }
        g_projection_sequence.last_observed_position = g_state.position_seconds;

        if (g_projection_sequence.distinct_samples >= kProjectionFrameMaxDistinctSamples ||
            g_projection_sequence.attempts >= kProjectionFrameMaxAttempts)
        {

            return;
        }

        if (g_projection_sequence.last_capture_position >= 0.0)
        {

            if (g_state.paused ||
                g_state.position_seconds - g_projection_sequence.last_capture_position <
                    kProjectionFrameSampleIntervalSeconds)
            {

                return;
            }
        }

        double source_aspect = g_state.video_display_aspect;
        if (!(source_aspect > 0.0) && g_state.video_display_width > 0 &&
            g_state.video_display_height > 0)
        {

            source_aspect = static_cast<double>(g_state.video_display_width) /
                            g_state.video_display_height;
        }
        if (!(source_aspect > 0.0) && g_state.video_width > 0 && g_state.video_height > 0)
        {

            source_aspect = static_cast<double>(g_state.video_width) *
                            std::max(0.01, g_state.video_pixel_aspect) / g_state.video_height;
        }
        if (!(source_aspect > 0.0) || !std::isfinite(source_aspect))
        {

            source_aspect = static_cast<double>(g_texture_width) / g_texture_height;
        }

        const int source_width = g_state.video_width > 0 ? g_state.video_width : g_texture_width;
        const int source_height = g_state.video_height > 0 ? g_state.video_height : g_texture_height;
        int sample_width = kProjectionFrameMaxDimension;
        int sample_height = static_cast<int>(std::lround(kProjectionFrameMaxDimension / source_aspect));
        if (source_aspect < 1.0)
        {

            sample_width = static_cast<int>(std::lround(kProjectionFrameMaxDimension * source_aspect));
            sample_height = kProjectionFrameMaxDimension;
        }
        if (sample_width < 40 || sample_height < 40)
        {

            g_projection_sequence.last_capture_position = g_state.position_seconds;
            ++g_projection_sequence.attempts;
            app_log("projection-frame",
                    "file=\"%s\" time=%.2f status=unavailable reason=aspect-preserving-sample-too-small source=%dx%d sample=%dx%d",
                    g_state.file_name, g_state.position_seconds, source_width, source_height,
                    sample_width, sample_height);
            return;
        }

        g_projection_sequence.last_capture_position = g_state.position_seconds;
        ++g_projection_sequence.attempts;
        std::vector<unsigned char> rgba(static_cast<std::size_t>(sample_width) *
                                        sample_height * 4);
        if (!media_player_get_projection_frame(rgba.data(), sample_width, sample_height))
        {

            app_log("projection-frame",
                    "file=\"%s\" time=%.2f status=unavailable reason=full-frame-readback-failed",
                    g_state.file_name, g_state.position_seconds);
            return;
        }

        ThumbnailVideoFrameFingerprint fingerprint;
        if (!thumbnail_video_make_frame_fingerprint(rgba.data(), sample_width, sample_height,
                                                     &fingerprint))
        {

            app_log("projection-frame",
                    "file=\"%s\" time=%.2f status=unavailable reason=fingerprint-failed sample=%dx%d",
                    g_state.file_name, g_state.position_seconds, sample_width, sample_height);
            return;
        }

        ThumbnailVideoFrameDifference difference;
        const bool baseline = !g_projection_sequence.has_previous_fingerprint;
        if (!baseline)
        {

            difference = thumbnail_video_compare_frame_fingerprints(
                g_projection_sequence.previous_fingerprint, fingerprint);
            g_projection_sequence.last_difference = difference.mean_absolute_difference;
            g_projection_sequence.last_changed_fraction = difference.changed_fraction;
            if (!difference.significant)
            {

                ++g_projection_sequence.similar_samples;
                app_log("projection-frame",
                        "file=\"%s\" time=%.2f status=skipped-similar diff=%.2f changed=%.3f threshold=6.50/0.150 distinct=%u/%u attempts=%u",
                        g_state.file_name, g_state.position_seconds,
                        difference.mean_absolute_difference, difference.changed_fraction,
                        g_projection_sequence.distinct_samples, kProjectionFrameMaxDistinctSamples,
                        g_projection_sequence.attempts);
                log_projection_sequence_summary();
                return;
            }
        }

        const ThumbnailVideoAnalysis analysis = thumbnail_video_analyze_rgba(
            rgba.data(), sample_width, sample_height);
        g_projection_sequence.previous_fingerprint = fingerprint;
        g_projection_sequence.has_previous_fingerprint = true;
        const VideoFormat active_format = video_format_get();
        const ThumbnailProjectionEvidence* active_projection = &analysis.mono_projection;
        if (active_format.stereo == VrStereo::SideBySide)
        {

            active_projection = &analysis.side_by_side_projection;
        }
        else if (active_format.stereo == VrStereo::TopBottom)
        {

            active_projection = &analysis.top_bottom_projection;
        }
        if (!thumbnail_video_projection_content_sufficient(*active_projection) ||
            active_projection->hint == ThumbnailProjectionHint::InsufficientDetail)
        {

            ++g_projection_sequence.low_content_samples;
            app_log("projection-frame",
                    "file=\"%s\" time=%.2f status=skipped-low-content active_stereo=\"%s\" active_hint=%s diff=%.2f changed=%.3f content_tiles=%u content_regions=%u attempts=%u",
                    g_state.file_name, g_state.position_seconds,
                    video_format_stereo_name(active_format.stereo),
                    thumbnail_projection_hint_name(active_projection->hint),
                    difference.mean_absolute_difference, difference.changed_fraction,
                    active_projection->content_active_tiles,
                    active_projection->content_active_regions,
                    g_projection_sequence.attempts);
            app_log("projection-frame-hints",
                    "mono=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/64 regions=%u/9 sbs=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/128 regions=%u/18 tb=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/128 regions=%u/18",
                    thumbnail_projection_hint_name(analysis.mono_projection.hint),
                    analysis.mono_projection.wrap_score, analysis.mono_projection.wrap_gradient_ratio,
                    analysis.mono_projection.fisheye_circle_score,
                    analysis.mono_projection.content_active_tiles,
                    analysis.mono_projection.content_active_regions,
                    thumbnail_projection_hint_name(analysis.side_by_side_projection.hint),
                    analysis.side_by_side_projection.wrap_score,
                    analysis.side_by_side_projection.wrap_gradient_ratio,
                    analysis.side_by_side_projection.fisheye_circle_score,
                    analysis.side_by_side_projection.content_active_tiles,
                    analysis.side_by_side_projection.content_active_regions,
                    thumbnail_projection_hint_name(analysis.top_bottom_projection.hint),
                    analysis.top_bottom_projection.wrap_score,
                    analysis.top_bottom_projection.wrap_gradient_ratio,
                    analysis.top_bottom_projection.fisheye_circle_score,
                    analysis.top_bottom_projection.content_active_tiles,
                    analysis.top_bottom_projection.content_active_regions);
            log_projection_sequence_summary();
            return;
        }

        ++g_projection_sequence.distinct_samples;
        accumulate_projection_hint(g_projection_sequence.mono, analysis.mono_projection);
        accumulate_projection_hint(g_projection_sequence.side_by_side,
                                   analysis.side_by_side_projection);
        accumulate_projection_hint(g_projection_sequence.top_bottom,
                                   analysis.top_bottom_projection);

        app_log("projection-frame",
                "file=\"%s\" time=%.2f status=%s diff=%.2f changed=%.3f sample=%dx%d distinct=%u/%u attempts=%u",
                g_state.file_name, g_state.position_seconds, baseline ? "baseline" : "accepted-distinct",
                difference.mean_absolute_difference, difference.changed_fraction,
                sample_width, sample_height, g_projection_sequence.distinct_samples,
                kProjectionFrameMaxDistinctSamples, g_projection_sequence.attempts);
        app_log("projection-frame-hints",
                "mono=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/64 regions=%u/9 sbs=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/128 regions=%u/18 tb=%s wrap=%.3f seam=%.3f fish=%.3f content=%u/128 regions=%u/18",
                thumbnail_projection_hint_name(analysis.mono_projection.hint),
                analysis.mono_projection.wrap_score, analysis.mono_projection.wrap_gradient_ratio,
                analysis.mono_projection.fisheye_circle_score,
                analysis.mono_projection.content_active_tiles,
                analysis.mono_projection.content_active_regions,
                thumbnail_projection_hint_name(analysis.side_by_side_projection.hint),
                analysis.side_by_side_projection.wrap_score,
                analysis.side_by_side_projection.wrap_gradient_ratio,
                analysis.side_by_side_projection.fisheye_circle_score,
                analysis.side_by_side_projection.content_active_tiles,
                analysis.side_by_side_projection.content_active_regions,
                thumbnail_projection_hint_name(analysis.top_bottom_projection.hint),
                analysis.top_bottom_projection.wrap_score,
                analysis.top_bottom_projection.wrap_gradient_ratio,
                analysis.top_bottom_projection.fisheye_circle_score,
                analysis.top_bottom_projection.content_active_tiles,
                analysis.top_bottom_projection.content_active_regions);
        log_projection_sequence_summary();
    }

    void release_analysis_slot(AnalysisPboSlot& slot)
    {

        if (slot.fence && g_gl.delete_sync)
        {

            g_gl.delete_sync(slot.fence);
        }

        slot.fence = nullptr;
        slot.in_flight = false;
    }

    void discard_analysis_readbacks(void)
    {

        for (AnalysisPboSlot& slot : g_analysis_slots)
        {

            if (slot.in_flight)
            {

                release_analysis_slot(slot);
                ++g_async_discarded;
            }
        }
    }

    void destroy_analysis_resources(void)
    {

        for (AnalysisPboSlot& slot : g_analysis_slots)
        {

            release_analysis_slot(slot);
            if (slot.pbo && g_gl.delete_buffers)
            {

                g_gl.delete_buffers(1, &slot.pbo);
            }
            slot.pbo = 0;
        }

        g_analysis_pbo_width = 0;
        g_analysis_pbo_height = 0;

        if (g_analysis_framebuffer && g_gl.delete_framebuffers)
        {

            g_gl.delete_framebuffers(1, &g_analysis_framebuffer);
        }

        if (g_analysis_texture)
        {

            glDeleteTextures(1, &g_analysis_texture);
        }

        g_analysis_framebuffer = 0;
        g_analysis_texture = 0;
        g_analysis_target_width = 0;
        g_analysis_target_height = 0;
    }

    bool ensure_analysis_pbos(int width, int height)
    {

        if (g_analysis_slots[0].pbo != 0 && g_analysis_pbo_width == width && g_analysis_pbo_height == height)
        {

            return true;
        }

        for (AnalysisPboSlot& slot : g_analysis_slots)
        {

            release_analysis_slot(slot);
            if (slot.pbo)
            {

                g_gl.delete_buffers(1, &slot.pbo);
                slot.pbo = 0;
            }
        }

        g_analysis_pbo_width = 0;
        g_analysis_pbo_height = 0;

        const ptrdiff_t byte_count = static_cast<ptrdiff_t>(width) * height * 4;
        for (AnalysisPboSlot& slot : g_analysis_slots)
        {

            g_gl.gen_buffers(1, &slot.pbo);
            
            if (!slot.pbo)
            {

                return false;
            }

            g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, slot.pbo);
            g_gl.buffer_data(GL_PIXEL_PACK_BUFFER, byte_count, nullptr, GL_STREAM_READ);
        }

        g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, 0);

        g_analysis_pbo_width = width;
        g_analysis_pbo_height = height;

        return true;
    }

    void log_async_stats_if_due(void)
    {

        const auto now = std::chrono::steady_clock::now();

        if (g_async_stats_start.time_since_epoch().count() == 0)
        {

            g_async_stats_start = now;

            return;
        }
        if (now - g_async_stats_start < std::chrono::seconds(5))
        {

            return;
        }

        app_log("media", "analysis async readback stats: queued=%llu harvested=%llu busy_skips=%llu superseded=%llu discarded=%llu "
                "queue_avg=%.3fms queue_max=%.3fms map_avg=%.3fms map_max=%.3fms latency_avg=%.1fms latency_max=%.1fms",
                g_async_queued, g_async_harvested, g_async_busy_skips, g_async_superseded, g_async_discarded,
                g_async_queued ? g_async_queue_total_ms / g_async_queued : 0.0, g_async_queue_max_ms,
                g_async_harvested ? g_async_map_total_ms / g_async_harvested : 0.0, g_async_map_max_ms,
                g_async_harvested ? g_async_latency_total_ms / g_async_harvested : 0.0, g_async_latency_max_ms);
        g_async_stats_start = now;
        g_async_queued = g_async_harvested = g_async_busy_skips = g_async_superseded = g_async_discarded = 0;
        g_async_queue_total_ms = g_async_queue_max_ms = 0.0;
        g_async_map_total_ms = g_async_map_max_ms = 0.0;
        g_async_latency_total_ms = g_async_latency_max_ms = 0.0;
    }

    void request_property_resync(void)
    {

        if (!g_mpv)
        {

            return;
        }

        struct Request
        {

            const char* name;
            mpv_format format;
        };

        static const Request requests[] = {
            {"time-pos", MPV_FORMAT_DOUBLE},
            {"duration", MPV_FORMAT_DOUBLE},
            {"volume", MPV_FORMAT_DOUBLE},
            {"container-fps", MPV_FORMAT_DOUBLE},
            {"pause", MPV_FORMAT_FLAG},
            {"mute", MPV_FORMAT_FLAG},
            {"video-params/w", MPV_FORMAT_INT64},
            {"video-params/h", MPV_FORMAT_INT64},
            {"video-params/par", MPV_FORMAT_DOUBLE},
            {"video-params/dw", MPV_FORMAT_INT64},
            {"video-params/dh", MPV_FORMAT_INT64},
            {"video-params/aspect", MPV_FORMAT_DOUBLE},
            {"video-params/stereo-in", MPV_FORMAT_STRING},
            {"video-codec", MPV_FORMAT_STRING},
            {"track-list", MPV_FORMAT_NODE},
        };

        g_resync_outstanding = 0;
        g_resync_start = std::chrono::steady_clock::now();

        for (const Request& request : requests)
        {

            if (mpv_get_property_async(g_mpv, 1, request.name, request.format) >= 0)
            {

                ++g_resync_outstanding;
            }
        }
    }

    void note_resync_reply(void)
    {

        if (g_resync_outstanding > 0 && --g_resync_outstanding == 0)
        {

            app_log("media", "FILE_LOADED property resync completed in %.2fms (async, UI not blocked)",
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - g_resync_start).count());
        }
    }

    void set_telemetry_string(char* destination, size_t size, const mpv_event_property* prop)
    {

        if (prop->format == MPV_FORMAT_STRING && prop->data && *static_cast<char**>(prop->data))
        {

            std::snprintf(destination, size, "%s", *static_cast<char**>(prop->data));
        }
        else
        {

            std::snprintf(destination, size, "n/a");
        }
    }

    const mpv_node* node_map_value(const mpv_node& node, const char* key)
    {

        if (node.format != MPV_FORMAT_NODE_MAP || !node.u.list || !key)
        {

            return nullptr;
        }

        const mpv_node_list* fields = node.u.list;
        for (int i = 0; i < fields->num; ++i)
        {

            if (fields->keys && fields->keys[i] && std::strcmp(fields->keys[i], key) == 0)
            {

                return &fields->values[i];
            }
        }

        return nullptr;
    }

    std::string node_string_value(const mpv_node& node, const char* key)
    {

        const mpv_node* value = node_map_value(node, key);
        if (value && value->format == MPV_FORMAT_STRING && value->u.string)
        {

            return value->u.string;
        }

        return {};
    }

    int node_int_value(const mpv_node& node, const char* key, int fallback = 0)
    {

        const mpv_node* value = node_map_value(node, key);
        if (!value) return fallback;
        if (value->format == MPV_FORMAT_INT64)
        {

            return static_cast<int>(std::clamp<int64_t>(value->u.int64,
                static_cast<int64_t>(std::numeric_limits<int>::min()),
                static_cast<int64_t>(std::numeric_limits<int>::max())));
        }
        if (value->format == MPV_FORMAT_DOUBLE && std::isfinite(value->u.double_))
        {

            return static_cast<int>(value->u.double_);
        }

        return fallback;
    }

    bool node_flag_value(const mpv_node& node, const char* key)
    {

        const mpv_node* value = node_map_value(node, key);
        if (!value) return false;
        if (value->format == MPV_FORMAT_FLAG) return value->u.flag != 0;
        if (value->format == MPV_FORMAT_INT64) return value->u.int64 != 0;
        if (value->format == MPV_FORMAT_STRING && value->u.string)
        {

            return std::strcmp(value->u.string, "yes") == 0 ||
                   std::strcmp(value->u.string, "true") == 0;
        }

        return false;
    }

    void update_track_list_cache(const mpv_node* tracks_node)
    {

        std::vector<MediaTrack> audio_tracks;
        std::vector<MediaTrack> subtitle_tracks;

        if (tracks_node && tracks_node->format == MPV_FORMAT_NODE_ARRAY && tracks_node->u.list)
        {

            const mpv_node_list* entries = tracks_node->u.list;
            for (int i = 0; i < entries->num; ++i)
            {

                const mpv_node& entry = entries->values[i];
                if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list)
                {

                    continue;
                }

                const std::string type = node_string_value(entry, "type");
                if (type != "audio" && type != "sub")
                {

                    continue;
                }

                MediaTrack track;
                track.id = node_int_value(entry, "id", -1);
                if (track.id < 0) continue;

                track.language = node_string_value(entry, "lang");
                track.title = node_string_value(entry, "title");
                track.codec = node_string_value(entry, "codec");
                track.codec_description = node_string_value(entry, "codec-desc");
                track.channel_layout = node_string_value(entry, "demux-channels");
                track.channel_count = node_int_value(entry, "demux-channel-count", 0);
                track.sample_rate = node_int_value(entry, "demux-samplerate", 0);
                track.selected = node_flag_value(entry, "selected");
                track.default_track = node_flag_value(entry, "default");
                track.forced = node_flag_value(entry, "forced");
                track.hearing_impaired = node_flag_value(entry, "hearing-impaired");
                track.external = node_flag_value(entry, "external");

                if (type == "audio")
                {

                    audio_tracks.push_back(std::move(track));
                }
                else
                {

                    const int main_selection = node_int_value(entry, "main-selection", 0);
                    if (main_selection == 0)
                    {

                        subtitle_tracks.push_back(std::move(track));
                    }
                }
            }
        }

        g_state.audio_tracks = std::move(audio_tracks);
        g_state.subtitle_tracks = std::move(subtitle_tracks);
    }

    void refresh_track_list_cache(void)
    {

        if (!g_mpv) return;

        mpv_node result = {};
        const int rc = mpv_get_property(g_mpv, "track-list", MPV_FORMAT_NODE, &result);
        if (rc >= 0)
        {

            update_track_list_cache(&result);
        }
        else
        {

            app_log("media", "Could not read track list: %s", mpv_error_string(rc));
        }
        mpv_free_node_contents(&result);
    }

    void handle_property_change(const mpv_event_property* prop)
    {

        if (!prop || !prop->name)
        {

            return;
        }

        const char* name = prop->name;

        if (std::strcmp(name, "track-list") == 0)
        {

            if (prop->format == MPV_FORMAT_NODE && prop->data)
            {

                update_track_list_cache(static_cast<const mpv_node*>(prop->data));
            }
            return;
        }

        if (std::strcmp(name, "hwdec-current") == 0)
        {

            char previous[sizeof(g_telemetry_hwdec)];
            std::snprintf(previous, sizeof(previous), "%s", g_telemetry_hwdec);
            set_telemetry_string(g_telemetry_hwdec, sizeof(g_telemetry_hwdec), prop);

            if (std::strcmp(previous, g_telemetry_hwdec) != 0)
            {

                app_log("media", "hwdec-current: %s -> %s (requested %s)",
                        previous, g_telemetry_hwdec, g_requested_hwdec.c_str());
            }
            return;
        }

        if (std::strcmp(name, "decoder-frame-drop-count") == 0)
        {

            set_telemetry_string(g_telemetry_decoder_drops, sizeof(g_telemetry_decoder_drops), prop);
            return;
        }

        if (std::strcmp(name, "frame-drop-count") == 0)
        {

            set_telemetry_string(g_telemetry_vo_drops, sizeof(g_telemetry_vo_drops), prop);
            return;
        }

        if (std::strcmp(name, "estimated-vf-fps") == 0)
        {

            set_telemetry_string(g_telemetry_estimated_fps, sizeof(g_telemetry_estimated_fps), prop);
            return;
        }

        if (std::strcmp(name, "video-params/pixelformat") == 0)
        {

            set_telemetry_string(g_telemetry_pixfmt, sizeof(g_telemetry_pixfmt), prop);
            return;
        }

        if (std::strcmp(name, "video-params/hw-pixelformat") == 0)
        {

            set_telemetry_string(g_telemetry_hw_pixfmt, sizeof(g_telemetry_hw_pixfmt), prop);
            return;
        }

        if (std::strcmp(name, "vo-delayed-frame-count") == 0)
        {

            set_telemetry_string(g_telemetry_vo_delayed, sizeof(g_telemetry_vo_delayed), prop);
            return;
        }

        if (std::strcmp(name, "mistimed-frame-count") == 0)
        {

            set_telemetry_string(g_telemetry_mistimed, sizeof(g_telemetry_mistimed), prop);
            return;
        }

        if (std::strcmp(name, "video-bitrate") == 0)
        {

            if (prop->format == MPV_FORMAT_DOUBLE && prop->data)
            {

                g_telemetry_bitrate_mbps = *static_cast<double*>(prop->data) / 1.0e6;
            }

            return;
        }

        if (std::strcmp(name, "demuxer-cache-duration") == 0)
        {

            if (prop->format == MPV_FORMAT_DOUBLE && prop->data)
            {

                g_telemetry_cache_secs = *static_cast<double*>(prop->data);
            }

            return;
        }

        if (prop->format == MPV_FORMAT_NONE || !prop->data)
        {

            return;
        }

        if (prop->format == MPV_FORMAT_DOUBLE)
        {

            const double value = *static_cast<double*>(prop->data);

            if (std::strcmp(name, "time-pos") == 0) g_state.position_seconds = value;
            else if (std::strcmp(name, "duration") == 0) g_state.duration_seconds = value;
            else if (std::strcmp(name, "volume") == 0) g_state.volume = value;
            else if (std::strcmp(name, "container-fps") == 0) g_state.fps = value;
            else if (std::strcmp(name, "video-params/par") == 0 && std::isfinite(value) && value > 0.0)
                g_state.video_pixel_aspect = std::clamp(value, 0.1, 10.0);
            else if (std::strcmp(name, "video-params/aspect") == 0 && std::isfinite(value) && value > 0.0)
                g_state.video_display_aspect = std::clamp(value, 0.1, 10.0);
        }
        else if (prop->format == MPV_FORMAT_FLAG)
        {

            const bool value = *static_cast<int*>(prop->data) != 0;
            if (std::strcmp(name, "pause") == 0) g_state.paused = value;
            else if (std::strcmp(name, "mute") == 0) g_state.muted = value;
        }
        else if (prop->format == MPV_FORMAT_INT64)
        {

            const int value = static_cast<int>(*static_cast<int64_t*>(prop->data));
            if (std::strcmp(name, "video-params/w") == 0) g_state.video_width = value;
            else if (std::strcmp(name, "video-params/h") == 0) g_state.video_height = value;
            else if (std::strcmp(name, "video-params/dw") == 0) g_state.video_display_width = value;
            else if (std::strcmp(name, "video-params/dh") == 0) g_state.video_display_height = value;
        }
        else if (prop->format == MPV_FORMAT_STRING)
        {

            if (std::strcmp(name, "video-codec") == 0)
            {

                std::snprintf(g_state.video_codec, sizeof(g_state.video_codec), "%s",
                            *static_cast<char**>(prop->data));
            }
            else if (std::strcmp(name, "video-params/stereo-in") == 0)
            {

                set_telemetry_string(g_state.video_stereo_mode,
                                     sizeof(g_state.video_stereo_mode), prop);
            }
        }
    }

    void observe_properties(void)
    {

        mpv_observe_property(g_mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "duration", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "volume", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "container-fps", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "pause", MPV_FORMAT_FLAG);
        mpv_observe_property(g_mpv, 0, "mute", MPV_FORMAT_FLAG);
        mpv_observe_property(g_mpv, 0, "video-params/w", MPV_FORMAT_INT64);
        mpv_observe_property(g_mpv, 0, "video-params/h", MPV_FORMAT_INT64);
        mpv_observe_property(g_mpv, 0, "video-params/par", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "video-params/dw", MPV_FORMAT_INT64);
        mpv_observe_property(g_mpv, 0, "video-params/dh", MPV_FORMAT_INT64);
        mpv_observe_property(g_mpv, 0, "video-params/aspect", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "video-params/stereo-in", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "video-codec", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "track-list", MPV_FORMAT_NODE);
        mpv_observe_property(g_mpv, 0, "hwdec-current", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "decoder-frame-drop-count", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "frame-drop-count", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "estimated-vf-fps", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "video-params/pixelformat", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "video-params/hw-pixelformat", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "vo-delayed-frame-count", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "mistimed-frame-count", MPV_FORMAT_STRING);
        mpv_observe_property(g_mpv, 0, "video-bitrate", MPV_FORMAT_DOUBLE);
        mpv_observe_property(g_mpv, 0, "demuxer-cache-duration", MPV_FORMAT_DOUBLE);
    }

    void destroy_render_target(void)
    {

        if (g_video_texture != 0)
        {

            glDeleteTextures(1, &g_video_texture);
            g_video_texture = 0;
        }

        if (g_framebuffer != 0 && g_gl.delete_framebuffers)
        {

            g_gl.delete_framebuffers(1, &g_framebuffer);
            g_framebuffer = 0;
        }

        g_texture_width = 0;
        g_texture_height = 0;
        g_state.video_texture = 0;
    }
}

bool media_player_initialize(void)
{

    app_log_init("tri_player.log");
    app_log("media", "Initializing libmpv backend");

    if (g_mpv)
    {

        return true;
    }

    g_state = {};
    g_subtitle_stereo_hint_applied = -1;
    g_subtitle_stereo_hint_retry_after = {};

    if (!load_opengl_functions())
    {

        set_error("The OpenGL framebuffer functions could not be loaded.");
        return false;
    }

    g_mpv = mpv_create();
    if (!g_mpv)
    {

        set_error("libmpv could not create a player instance.");
        return false;
    }

    mpv_set_option_string(g_mpv, "vo", "libmpv");
    mpv_set_option_string(g_mpv, "terminal", "no");
    mpv_set_option_string(g_mpv, "msg-level", "all=warn");

    const std::string hwdec_option = env_string("TRI_PLAYER_HWDEC", "auto");
    g_block_for_target_time = env_string("TRI_PLAYER_MPV_BLOCK", "0") == "1";
    g_render_on_update = env_string("TRI_PLAYER_RENDER_ON_UPDATE", "1") != "0";
    g_report_every_swap = env_string("TRI_PLAYER_REPORT_EVERY_SWAP", "1") != "0";
    g_requested_hwdec = hwdec_option;

    mpv_set_option_string(g_mpv, "hwdec", hwdec_option.c_str());

    {
        const std::string extra_opts = env_string("TRI_PLAYER_MPV_OPTS", "");
        size_t pos = 0;

        while (pos < extra_opts.size())
        {

            size_t end = extra_opts.find(';', pos);
            if (end == std::string::npos) end = extra_opts.size();
            const std::string item = extra_opts.substr(pos, end - pos);
            pos = end + 1;
            const size_t eq = item.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            const std::string key = item.substr(0, eq);
            const std::string value = item.substr(eq + 1);
            const int rc = mpv_set_option_string(g_mpv, key.c_str(), value.c_str());
            app_log("media", "TRI_PLAYER_MPV_OPTS: %s=%s -> %s", key.c_str(), value.c_str(),
                    rc >= 0 ? "ok" : mpv_error_string(rc));
        }
    }

    const int language_result = mpv_set_option_string(g_mpv, "alang", "en");
    if (language_result < 0)
    {

        app_log("media", "Could not set English audio preference: %s", mpv_error_string(language_result));
    }

    app_log("media", "libmpv options: vo=libmpv hwdec=%s alang=en pause_on_load=yes keep-open=yes block_for_target_time=%d render_on_update=%d report_every_swap=%d",
            hwdec_option.c_str(), g_block_for_target_time ? 1 : 0, g_render_on_update ? 1 : 0,
            g_report_every_swap ? 1 : 0);
    mpv_set_option_string(g_mpv, "keep-open", "yes");
    mpv_set_option_string(g_mpv, "osc", "no");
    mpv_set_option_string(g_mpv, "input-default-bindings", "no");
    mpv_set_option_string(g_mpv, "input-vo-keyboard", "no");
    mpv_set_option_string(g_mpv, "pause", "yes");

    const int initialize_result = mpv_initialize(g_mpv);
    if (initialize_result < 0)
    {

        set_mpv_error("libmpv initialization failed", initialize_result);
        mpv_terminate_destroy(g_mpv);
        g_mpv = nullptr;

        return false;
    }

    observe_properties();

    const std::string initial_log_level = app_log_is_enabled()
        ? env_string("TRI_PLAYER_MPV_LOG", "warn") : "no";
    mpv_request_log_messages(g_mpv, initial_log_level.c_str());

    mpv_opengl_init_params gl_init = {};
    gl_init.get_proc_address = get_gl_proc_address;

    char* api_type = const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL);
    mpv_render_param render_params[] = {
        {MPV_RENDER_PARAM_API_TYPE, api_type},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };

    const int render_result = mpv_render_context_create(&g_render_context, g_mpv, render_params);
    if (render_result < 0)
    {

        set_mpv_error("libmpv OpenGL renderer initialization failed", render_result);
        mpv_terminate_destroy(g_mpv);
        g_mpv = nullptr;

        return false;
    }

    if (g_render_on_update)
    {

        g_render_update_pending.store(true, std::memory_order_release);
        g_force_next_render = true;
        mpv_render_context_set_update_callback(g_render_context, on_mpv_render_update, nullptr);
    }

    g_state.available = true;
    g_state.paused = true;

    publish_state_snapshot();

    app_log("media", "libmpv initialized; OpenGL render context ready");
    {

        const char* gl_renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* gl_vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
        const char* gl_version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        app_log("media", "GPU: renderer=%s vendor=%s GL=%s",
                gl_renderer ? gl_renderer : "?", gl_vendor ? gl_vendor : "?",
                gl_version ? gl_version : "?");
    }

    return true;
}

void media_player_set_logging_enabled(bool enabled)
{

    if (!g_mpv) return;

    if (enabled && app_log_is_enabled())
    {

        const std::string level = env_string("TRI_PLAYER_MPV_LOG", "warn");
        mpv_request_log_messages(g_mpv, level.c_str());
    }
    else
    {

        mpv_request_log_messages(g_mpv, "no");
    }
}

void media_player_shutdown(void)
{

    app_log("media", "Shutting down media backend");
    if (g_render_context)
    {

        mpv_render_context_set_update_callback(g_render_context, nullptr, nullptr);
        mpv_render_context_free(g_render_context);

        g_render_context = nullptr;
    }

    destroy_analysis_resources();
    destroy_projection_target();
    reset_projection_frame_sequence();
    vr_preview_shutdown();
    destroy_render_target();

    if (g_mpv)
    {

        mpv_terminate_destroy(g_mpv);
        g_mpv = nullptr;
    }

    g_state = {};
    g_subtitle_stereo_hint_applied = -1;
    g_subtitle_stereo_hint_retry_after = {};
    g_vr_preview_enabled = false;
    g_vr_preview_suppressed = false;
    g_vr_preview_yaw = 0.0f;
    g_vr_preview_pitch = 0.0f;
    g_vr_preview_camera_fov = 90.0f;

    publish_state_snapshot();
}

void media_player_update(void)
{

    if (!g_mpv)
    {

        return;
    }

    while (true)
    {

        const mpv_event* event = mpv_wait_event(g_mpv, 0.0);

        if (!event || event->event_id == MPV_EVENT_NONE)
        {

            break;
        }

        if (event->event_id == MPV_EVENT_START_FILE)
        {

            g_mpv_log_lines = 0;
            g_subtitle_stereo_hint_applied = -1;
            g_subtitle_stereo_hint_retry_after = {};
            app_log("media", "mpv event: START_FILE");
        }
        else if (event->event_id == MPV_EVENT_LOG_MESSAGE && app_log_is_enabled())
        {

            const mpv_event_log_message* message = static_cast<const mpv_event_log_message*>(event->data);

            if (message && message->text && g_mpv_log_lines < kMpvLogLineCap)
            {

                std::string text = message->text;

                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                {

                    text.pop_back();
                }
                app_log("mpv", "[%s] %s: %s", message->prefix ? message->prefix : "?",
                        message->level ? message->level : "?", text.c_str());
                if (++g_mpv_log_lines == kMpvLogLineCap)
                {

                    app_log("mpv", "log line cap reached for this file; further mpv messages are not logged");
                }
            }
        }
        else if (event->event_id == MPV_EVENT_FILE_LOADED)
        {

            int pause_flag = 1;
            const int pause_result = mpv_set_property(g_mpv, "pause", MPV_FORMAT_FLAG, &pause_flag);

            if (pause_result < 0)
            {
                app_log("media", "Could not enforce paused-on-load state: %s", mpv_error_string(pause_result));
            }
            g_state.loaded = true;
            g_state.paused = true;
            g_force_next_render = true;

            app_log("media", "mpv event: FILE_LOADED (paused; press Play to start)");

            g_state.error[0] = '\0';

            const int audio_select_result = mpv_set_property_string(g_mpv, "aid", "auto");
            if (audio_select_result < 0)
            {

                app_log("media", "Could not apply automatic audio selection: %s",
                        mpv_error_string(audio_select_result));
            }
            const int subtitle_select_result = mpv_set_property_string(g_mpv, "sid", "no");
            if (subtitle_select_result < 0)
            {

                app_log("media", "Could not disable subtitles on load: %s",
                        mpv_error_string(subtitle_select_result));
            }
            refresh_track_list_cache();

            g_hwdec_warned = false;
            request_property_resync();
        }
        else if (event->event_id == MPV_EVENT_GET_PROPERTY_REPLY)
        {

            if (event->error >= 0)
            {

                handle_property_change(static_cast<const mpv_event_property*>(event->data));
            }

            note_resync_reply();
        }
        else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE)
        {

            handle_property_change(static_cast<const mpv_event_property*>(event->data));
        }
        else if (event->event_id == MPV_EVENT_END_FILE)
        {

            const mpv_event_end_file* end_file =
                static_cast<const mpv_event_end_file*>(event->data);
            if (end_file && end_file->reason == MPV_END_FILE_REASON_ERROR)
            {

                set_mpv_error("Could not play the selected video", end_file->error);
            }

            app_log("media", "mpv event: END_FILE reason=%d error=%d",
                    end_file ? static_cast<int>(end_file->reason) : -1,
                    end_file ? end_file->error : 0);
            g_state.loaded = false;
            g_state.paused = true;
        }
    }

    sync_subtitle_stereo_hint();
    publish_state_snapshot();

    const auto now = std::chrono::steady_clock::now();
    if (g_state.loaded && (g_last_telemetry_log.time_since_epoch().count() == 0 ||
        now - g_last_telemetry_log >= std::chrono::seconds(2)))
    {

        app_log("media", "telemetry pos=%.2fs fps=%.2f size=%dx%d codec=%s hwdec=%s decoder_drops=%s vo_drops=%s estimated_fps=%s",
                g_state.position_seconds, g_state.fps, g_state.video_width, g_state.video_height,
                g_state.video_codec, g_telemetry_hwdec, g_telemetry_decoder_drops,
                g_telemetry_vo_drops, g_telemetry_estimated_fps);
        app_log("media", "telemetry+ pixfmt=%s hw_pixfmt=%s bitrate=%.1fMbps cache_ahead=%.1fs vo_delayed=%s mistimed=%s",
                g_telemetry_pixfmt, g_telemetry_hw_pixfmt, g_telemetry_bitrate_mbps,
                g_telemetry_cache_secs, g_telemetry_vo_delayed, g_telemetry_mistimed);

        if (!g_hwdec_warned && std::strcmp(g_telemetry_hwdec, "no") == 0 && g_requested_hwdec != "no")
        {

            app_log("media", "WARNING: hwdec requested=%s but mpv is decoding in software (hwdec-current=no); "
                    "expect dropped frames. Try TRI_PLAYER_HWDEC=d3d11va-copy or nvdec-copy.",
                    g_requested_hwdec.c_str());
            g_hwdec_warned = true;
        }

        g_last_telemetry_log = now;
    }

    static auto last_flush = std::chrono::steady_clock::now();
    if (now - last_flush >= std::chrono::milliseconds(500))
    {

        app_log_flush();
        last_flush = now;
    }
}

void media_player_render(int width, int height)
{

    if (!g_render_context || !g_state.loaded || width <= 0 || height <= 0)
    {

        return;
    }

    int render_width = width;
    int render_height = height;

    if (g_vr_preview_enabled && g_state.video_width > 0 && g_state.video_height > 0)
    {

        const int source_width = g_state.video_display_width > 0
            ? g_state.video_display_width : g_state.video_width;
        const int source_height = g_state.video_display_height > 0
            ? g_state.video_display_height : g_state.video_height;

        double scale = 1.0;
        int eye_width = 0;
        int eye_height = 0;
        int vr_source_limit = 0;

        if (g_vr_preview_suppressed &&
            vr_session_get_recommended_eye_size(&eye_width, &eye_height))
        {

            vr_source_limit = 2 * std::max(eye_width, eye_height);
            const int source_longest = std::max(source_width, source_height);
            if (source_longest > vr_source_limit)
            {

                scale = std::min(scale, static_cast<double>(vr_source_limit) / source_longest);
            }
        }

        GLint max_texture_size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_size);
        if (max_texture_size > 0)
        {

            scale = std::min(scale, std::min(static_cast<double>(max_texture_size) / source_width,
                                             static_cast<double>(max_texture_size) / source_height));
        }

        if (scale < 0.9999)
        {

            render_width = std::max(2, static_cast<int>(std::lround(source_width * scale)) & ~1);
            render_height = std::max(2, static_cast<int>(std::lround(source_height * scale)) & ~1);
        }
        else
        {

            render_width = source_width;
            render_height = source_height;
        }

        if (scale < 0.9999)
        {

            static int last_source_width = 0;
            static int last_source_height = 0;
            static int last_target_width = 0;
            static int last_target_height = 0;

            if (last_source_width != source_width || last_source_height != source_height ||
                last_target_width != render_width || last_target_height != render_height)
            {

                if (vr_source_limit > 0)
                {

                    app_log("vr", "OpenXR display target scaled %dx%d -> %dx%d (eye %dx%d, source limit %d px)",
                            source_width, source_height, render_width, render_height,
                            eye_width, eye_height, vr_source_limit);
                }
                else
                {

                    app_log("vr", "Display frame %dx%d exceeds GL_MAX_TEXTURE_SIZE=%d; target capped at %dx%d",
                            source_width, source_height, max_texture_size,
                            render_width, render_height);
                }

                last_source_width = source_width;
                last_source_height = source_height;
                last_target_width = render_width;
                last_target_height = render_height;
            }
        }
    }

    const GLuint texture_before = g_video_texture;
    if (!create_render_target(render_width, render_height))
    {

        if (!g_vr_preview_enabled || (render_width == width && render_height == height))
        {

            return;
        }

        app_log("vr", "Native-resolution preview target unavailable; disabling desktop preview and retrying at %dx%d",
                width, height);
        media_player_set_vr_preview_enabled(false);

        render_width = width;
        render_height = height;

        if (!create_render_target(render_width, render_height))
        {

            return;
        }
    }
    if (g_video_texture != texture_before)
    {

        g_force_next_render = true;
    }

    bool should_render = true;
    if (g_render_on_update)
    {

        const auto gate_now = std::chrono::steady_clock::now();
        should_render = g_force_next_render ||
            g_last_render_time.time_since_epoch().count() == 0 ||
            gate_now - g_last_render_time >= kRenderSafetyInterval;

        if (g_render_update_pending.exchange(false, std::memory_order_acquire))
        {

            if (mpv_render_context_update(g_render_context) & MPV_RENDER_UPDATE_FRAME)
            {

                should_render = true;
            }
        }

        if (!should_render)
        {

            ++g_render_skip_count;
        }
        else
        {

            g_force_next_render = false;
        }
    }

    if (should_render)
    {

        GLint previous_framebuffer = 0;
        GLint previous_viewport[4] = {};

        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_framebuffer);
        glGetIntegerv(GL_VIEWPORT, previous_viewport);

        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_framebuffer);
        glViewport(0, 0, render_width, render_height);

        mpv_opengl_fbo fbo = {};

        fbo.fbo = static_cast<int>(g_framebuffer);
        fbo.w = render_width;
        fbo.h = render_height;
        fbo.internal_format = GL_RGBA8;

        int flip_y = 0;
        int block_for_target_time = g_block_for_target_time ? 1 : 0;
        mpv_render_param render_params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block_for_target_time},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };

        const auto render_start = std::chrono::steady_clock::now();
        const int render_result = mpv_render_context_render(g_render_context, render_params);
        const double render_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - render_start).count();
        g_last_render_time = render_start;
        g_rendered_since_swap = true;
        ++g_render_count;
        g_render_total_ms += render_ms;
        g_render_max_ms = std::max(g_render_max_ms, render_ms);
        if (render_ms >= 20.0)
        {

            ++g_render_slow_count;
            app_log("media", "SLOW mpv_render_context_render %.2fms (%dx%d)",
                    render_ms, render_width, render_height);
        }
        const auto stats_now = std::chrono::steady_clock::now();
        
        if (g_render_stats_start.time_since_epoch().count() == 0) g_render_stats_start = stats_now;
        
        if (stats_now - g_render_stats_start >= std::chrono::seconds(5))
        {

            app_log("media", "render stats: calls=%llu skipped=%llu avg=%.2fms max=%.2fms slow_calls(>=20ms)=%llu",
                    g_render_count, g_render_skip_count,
                    g_render_count ? g_render_total_ms / g_render_count : 0.0,
                    g_render_max_ms, g_render_slow_count);
            g_render_skip_count = 0;
            g_render_stats_start = stats_now;
            g_render_count = 0;
            g_render_total_ms = 0.0;
            g_render_max_ms = 0.0;
            g_render_slow_count = 0;
        }

        g_gl.bind_framebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous_framebuffer));
        glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);

        if (render_result < 0)
        {

            set_mpv_error("Video rendering failed", render_result);
        }
        else
        {

            sample_projection_frame_if_due();
        }
    }

    g_state.video_texture = g_video_texture;
    
    if (g_vr_preview_enabled && !g_vr_preview_suppressed)
    {

        const unsigned int preview_texture = vr_preview_render(
            g_video_texture, render_width, render_height, width, height, video_format_get(),
            g_vr_preview_yaw, g_vr_preview_pitch, g_vr_preview_camera_fov);
        if (preview_texture)
        {

            g_state.video_texture = preview_texture;
        }
        else
        {

            g_vr_preview_enabled = false;
            g_force_next_render = true;

            app_log("vr", "Desktop preview failed; returning to the normal flat video output");
        }
    }
}

unsigned int media_player_get_source_texture(int* width, int* height)
{

    if (width) *width = g_texture_width;
    if (height) *height = g_texture_height;

    return g_state.loaded ? g_video_texture : 0;
}

void media_player_set_vr_preview_enabled(bool enabled)
{

    if (enabled == g_vr_preview_enabled)
    {

        return;
    }

    g_vr_preview_enabled = enabled;
    g_force_next_render = true;
    g_last_render_time = {};

    media_player_discard_analysis_readbacks();
    app_log("vr", "Desktop VR preview %s", enabled ? "on" : "off");
}

bool media_player_vr_preview_enabled(void)
{

    return g_vr_preview_enabled;
}

void media_player_set_vr_preview_suppressed(bool suppressed)
{

    if (suppressed == g_vr_preview_suppressed)
    {

        return;
    }

    g_vr_preview_suppressed = suppressed;
    app_log("vr", "Desktop projection pass %s while OpenXR is active",
            suppressed ? "suspended" : "resumed");
}

void media_player_set_vr_preview_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees)
{

    g_vr_preview_yaw = std::fmod(yaw_degrees, 360.0f);
    g_vr_preview_pitch = std::clamp(pitch_degrees, -89.0f, 89.0f);
    g_vr_preview_camera_fov = std::clamp(camera_fov_degrees, 35.0f, 120.0f);
}

bool media_player_get_analysis_frame(unsigned char* rgba, int width, int height)
{

    if (!g_render_context || !g_state.loaded || !g_framebuffer || !rgba ||
        width <= 0 || height <= 0 || !g_gl.blit_framebuffer)
    {

        return false;
    }

    if (!ensure_analysis_target(width, height))
    {

        return false;
    }

    GLint previous_read = 0;
    GLint previous_draw = 0;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_framebuffer);
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, g_analysis_framebuffer);

    const auto blit_start = std::chrono::steady_clock::now();
    const AnalysisRect source = analysis_source_rect();

    g_gl.blit_framebuffer(source.x0, source.y0, source.x1, source.y1,
                          0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    const double blit_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - blit_start).count();
    if (blit_ms >= 5.0)
    {

        app_log("media", "SLOW analysis glBlitFramebuffer %.2fms (%dx%d -> %dx%d)",
                blit_ms, g_texture_width, g_texture_height, width, height);
    }

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_analysis_framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    const auto readback_start = std::chrono::steady_clock::now();
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    const double readback_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - readback_start).count();
    ++g_analysis_count;
    g_analysis_total_ms += readback_ms;
    g_analysis_max_ms = std::max(g_analysis_max_ms, readback_ms);
    if (readback_ms >= 5.0)
    {

        app_log("media", "SLOW analysis glReadPixels %.2fms (%dx%d)", readback_ms, width, height);
    }
    const auto analysis_now = std::chrono::steady_clock::now();
    
    if (g_analysis_stats_start.time_since_epoch().count() == 0) g_analysis_stats_start = analysis_now;
    
    if (analysis_now - g_analysis_stats_start >= std::chrono::seconds(5))
    {

        app_log("media", "analysis readback stats: calls=%llu avg=%.2fms max=%.2fms",
                g_analysis_count, g_analysis_count ? g_analysis_total_ms / g_analysis_count : 0.0,
                g_analysis_max_ms);
        g_analysis_stats_start = analysis_now;
        g_analysis_count = 0;
        g_analysis_total_ms = 0.0;
        g_analysis_max_ms = 0.0;
    }

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));

    return true;
}

bool media_player_get_projection_frame(unsigned char* rgba, int width, int height)
{

    if (!g_render_context || !g_state.loaded || !g_framebuffer || !rgba ||
        width <= 0 || height <= 0 || !g_gl.blit_framebuffer ||
        g_texture_width <= 0 || g_texture_height <= 0)
    {

        return false;
    }

    if (!ensure_projection_target(width, height))
    {

        return false;
    }

    GLint source_x0 = 0;
    GLint source_y0 = 0;
    GLint source_x1 = g_texture_width;
    GLint source_y1 = g_texture_height;
    double source_aspect = g_state.video_display_aspect;
    if (!(source_aspect > 0.0) && g_state.video_display_width > 0 &&
        g_state.video_display_height > 0)
    {

        source_aspect = static_cast<double>(g_state.video_display_width) /
                        g_state.video_display_height;
    }
    if (!(source_aspect > 0.0) && g_state.video_width > 0 && g_state.video_height > 0)
    {

        source_aspect = static_cast<double>(g_state.video_width) *
                        std::max(0.01, g_state.video_pixel_aspect) / g_state.video_height;
    }

    const double target_aspect = static_cast<double>(g_texture_width) / g_texture_height;
    if (source_aspect > 0.0 && std::isfinite(source_aspect) && target_aspect > 0.0)
    {

        if (target_aspect > source_aspect)
        {

            const int crop_width = std::clamp(
                static_cast<int>(std::lround(g_texture_height * source_aspect)), 1, g_texture_width);
            source_x0 = (g_texture_width - crop_width) / 2;
            source_x1 = source_x0 + crop_width;
        }
        else if (target_aspect < source_aspect)
        {

            const int crop_height = std::clamp(
                static_cast<int>(std::lround(g_texture_width / source_aspect)), 1, g_texture_height);
            source_y0 = (g_texture_height - crop_height) / 2;
            source_y1 = source_y0 + crop_height;
        }
    }

    GLint previous_read = 0;
    GLint previous_draw = 0;
    GLint previous_pack = 0;
    GLint previous_pack_buffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);
    glGetIntegerv(GL_PACK_ALIGNMENT, &previous_pack);
    if (g_gl.bind_buffer)
    {

        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous_pack_buffer);
        g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    }

    app_log("projection-readback",
            "file=\"%s\" source=%dx%d crop=(%d,%d)-(%d,%d) aspect=%.3f sample=%dx%d",
            g_state.file_name, g_texture_width, g_texture_height, source_x0, source_y0,
            source_x1, source_y1, source_aspect, width, height);

    const auto readback_start = std::chrono::steady_clock::now();
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_framebuffer);
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, g_projection_framebuffer);
    g_gl.blit_framebuffer(source_x0, source_y0, source_x1, source_y1,
                          0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_projection_framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    const double readback_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - readback_start).count();
    if (readback_ms >= 5.0)
    {

        app_log("media", "SLOW projection frame readback %.2fms (%dx%d)",
                readback_ms, width, height);
    }

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));
    glPixelStorei(GL_PACK_ALIGNMENT, previous_pack);
    if (g_gl.bind_buffer)
    {

        g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previous_pack_buffer));
    }
    return true;
}

bool media_player_analysis_readback_is_async(void)
{

    return g_async_readback_supported && !g_async_readback_failed;
}

bool media_player_queue_analysis_readback(int width, int height, const MediaAnalysisFrameTag& tag)
{

    if (!media_player_analysis_readback_is_async() || !g_render_context || !g_state.loaded ||
        !g_framebuffer || width <= 0 || height <= 0)
    {

        return false;
    }

    GLint previous_pack = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous_pack);

    if (!ensure_analysis_target(width, height) || !ensure_analysis_pbos(width, height))
    {

        g_async_readback_failed = true;
        app_log("media", "analysis async readback setup failed; falling back to synchronous readback");
        g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previous_pack));
        return false;
    }

    AnalysisPboSlot* slot = nullptr;
    for (AnalysisPboSlot& candidate : g_analysis_slots)
    {

        if (!candidate.in_flight && (!slot || candidate.sequence < slot->sequence))
        {

            slot = &candidate;
        }
    }
    if (!slot)
    {

        ++g_async_busy_skips;
        g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previous_pack));
        return false;
    }

    const auto queue_start = std::chrono::steady_clock::now();

    GLint previous_read = 0;
    GLint previous_draw = 0;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_framebuffer);
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, g_analysis_framebuffer);

    const AnalysisRect source = analysis_source_rect();
    g_gl.blit_framebuffer(source.x0, source.y0, source.x1, source.y1,
                          0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, g_analysis_framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, slot->pbo);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previous_pack));

    OpenGlFunctions::GlSyncHandle fence = g_gl.fence_sync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));

    if (!fence)
    {

        g_async_readback_failed = true;
        app_log("media", "glFenceSync failed; falling back to synchronous analysis readback");

        return false;
    }

    slot->fence = fence;
    slot->in_flight = true;
    slot->sequence = ++g_analysis_sequence;
    slot->tag = tag;
    slot->queued_at = queue_start;

    const double queue_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - queue_start).count();
    ++g_async_queued;
    g_async_queue_total_ms += queue_ms;
    g_async_queue_max_ms = std::max(g_async_queue_max_ms, queue_ms);
    if (queue_ms >= 5.0)
    {

        app_log("media", "SLOW analysis async queue %.2fms (%dx%d)", queue_ms, width, height);
    }
    return true;
}

bool media_player_take_analysis_frame(unsigned char* rgba, size_t capacity, MediaAnalysisFrameTag* tag_out)
{

    if (!g_async_readback_supported || !rgba)
    {

        return false;
    }

    log_async_stats_if_due();

    AnalysisPboSlot* completed[kAnalysisPboCount] = {};
    int completed_count = 0;
    for (AnalysisPboSlot& slot : g_analysis_slots)
    {

        if (!slot.in_flight)
        {

            continue;
        }
        const GLenum status = g_gl.client_wait_sync(slot.fence, 0, 0);
        if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED)
        {

            completed[completed_count++] = &slot;
        }
        else if (status == GL_WAIT_FAILED)
        {

            app_log("media", "glClientWaitSync failed; dropping analysis readback");
            release_analysis_slot(slot);
            ++g_async_discarded;
        }
    }
    if (completed_count == 0)
    {

        return false;
    }

    AnalysisPboSlot* newest = completed[0];
    for (int i = 1; i < completed_count; ++i)
    {

        if (completed[i]->sequence > newest->sequence)
        {

            newest = completed[i];
        }
    }
    for (AnalysisPboSlot& slot : g_analysis_slots)
    {

        if (slot.in_flight && &slot != newest && slot.sequence < newest->sequence)
        {

            release_analysis_slot(slot);
            ++g_async_superseded;
        }
    }

    const size_t byte_count = static_cast<size_t>(g_analysis_pbo_width) * g_analysis_pbo_height * 4;
    if (byte_count == 0 || capacity < byte_count)
    {

        release_analysis_slot(*newest);
        return false;
    }

    const auto map_start = std::chrono::steady_clock::now();
    GLint previous_pack = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous_pack);
    g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, newest->pbo);
    void* mapped = g_gl.map_buffer_range
        ? g_gl.map_buffer_range(GL_PIXEL_PACK_BUFFER, 0, static_cast<ptrdiff_t>(byte_count), GL_MAP_READ_BIT)
        : g_gl.map_buffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
    bool copied = false;
    
    if (mapped)
    {

        std::memcpy(rgba, mapped, byte_count);
        g_gl.unmap_buffer(GL_PIXEL_PACK_BUFFER);
        copied = true;
    }
    g_gl.bind_buffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previous_pack));

    const auto now = std::chrono::steady_clock::now();
    const MediaAnalysisFrameTag tag = newest->tag;
    const double latency_ms = std::chrono::duration<double, std::milli>(now - newest->queued_at).count();
    release_analysis_slot(*newest);

    if (!copied)
    {

        app_log("media", "glMapBuffer failed for analysis PBO; dropping frame");
        ++g_async_discarded;

        return false;
    }

    const double map_ms = std::chrono::duration<double, std::milli>(now - map_start).count();
    
    ++g_async_harvested;
    g_async_map_total_ms += map_ms;
    g_async_map_max_ms = std::max(g_async_map_max_ms, map_ms);
    g_async_latency_total_ms += latency_ms;
    g_async_latency_max_ms = std::max(g_async_latency_max_ms, latency_ms);
    
    if (map_ms >= 5.0)
    {

        app_log("media", "SLOW analysis PBO map/copy %.2fms", map_ms);
    }

    if (tag_out)
    {

        *tag_out = tag;
    }

    return true;
}

void media_player_discard_analysis_readbacks(void)
{

    if (g_async_readback_supported)
    {

        discard_analysis_readbacks();
    }
}

void media_player_report_swap(void)
{

    if (g_render_context && g_state.loaded && (!g_render_on_update || g_report_every_swap || g_rendered_since_swap))
    {

        mpv_render_context_report_swap(g_render_context);
    }

    g_rendered_since_swap = false;
}

bool media_player_open(const std::filesystem::path& path)
{

    if (!g_mpv || path.empty())
    {

        set_error("The video backend is not initialized.");
        return false;
    }

    reset_projection_frame_sequence();
    const std::u8string path_utf8 = path.u8string();
    const std::string path_string(reinterpret_cast<const char*>(path_utf8.data()), path_utf8.size());
    int pause_flag = 1;
    const int pause_result = mpv_set_property(g_mpv, "pause", MPV_FORMAT_FLAG, &pause_flag);
    
    if (pause_result < 0)
    {

        app_log("media", "Could not pause player before load: %s", mpv_error_string(pause_result));
    }

    const char* command[] = {"loadfile", path_string.c_str(), "replace", nullptr};
    app_log("media", "Opening video (paused): %s", path_string.c_str());
    const int result = mpv_command(g_mpv, command);
    if (result < 0)
    {

        app_log("media", "mpv loadfile failed: %s", mpv_error_string(result));
        set_mpv_error("Could not open the selected video", result);
        return false;
    }

    if (depth_inference_is_enabled())
    {

        depth_inference_set_enabled(false);
        app_log("depth-inference", "Depth feature disabled because a video was loaded: '%ls'",
                path.c_str());
    }

    pause_flag = 1;
    const int pause_after_load_result = mpv_set_property(g_mpv, "pause", MPV_FORMAT_FLAG, &pause_flag);

    if (pause_after_load_result < 0)
    {

        app_log("media", "Could not reassert paused-on-load state: %s", mpv_error_string(pause_after_load_result));
    }
    ++g_control_revision;

    media_player_discard_analysis_readbacks();
    
    g_force_next_render = true;
    g_state.loaded = false;
    g_state.paused = true;
    g_state.position_seconds = 0.0;
    g_state.duration_seconds = 0.0;
    g_state.video_width = 0;
    g_state.video_height = 0;
    g_state.video_pixel_aspect = 1.0;
    g_state.video_display_width = 0;
    g_state.video_display_height = 0;
    g_state.video_display_aspect = 0.0;
    g_state.video_stereo_mode[0] = '\0';
    g_state.audio_tracks.clear();
    g_state.subtitle_tracks.clear();
    g_state.fps = 0.0;
    g_state.video_codec[0] = '\0';
    g_state.error[0] = '\0';

    const std::wstring file_name = path.filename().wstring();
    const int name_length = WideCharToMultiByte(CP_UTF8, 0, file_name.c_str(),
        static_cast<int>(file_name.size()), nullptr, 0, nullptr, nullptr);
    if (name_length > 0)
    {

        std::string utf8_name(static_cast<size_t>(name_length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, file_name.c_str(), static_cast<int>(file_name.size()),
                            utf8_name.data(), name_length, nullptr, nullptr);
        std::snprintf(g_state.file_name, sizeof(g_state.file_name), "%s", utf8_name.c_str());
    }

    publish_state_snapshot();

    return true;
}

void media_player_set_paused(bool paused)
{

    if (!g_mpv)
    {

        return;
    }

    ++g_control_revision;
    int value = paused ? 1 : 0;
    mpv_set_property(g_mpv, "pause", MPV_FORMAT_FLAG, &value);
}

bool media_player_stop(void)
{

    if (!g_mpv)
    {
        return false;
    }

    ++g_control_revision;
    int pause_flag = 1;
    mpv_set_property(g_mpv, "pause", MPV_FORMAT_FLAG, &pause_flag);
    const char* command[] = {"stop", nullptr};
    const int result = mpv_command(g_mpv, command);

    if (result < 0)
    {

        app_log("media", "mpv stop failed: %s", mpv_error_string(result));
        set_mpv_error("Could not stop playback", result);
        return false;
    }

    media_player_discard_analysis_readbacks();
    reset_projection_frame_sequence();

    g_force_next_render = true;
    g_state.loaded = false;
    g_state.paused = true;
    g_state.position_seconds = 0.0;
    g_state.duration_seconds = 0.0;
    g_state.video_width = 0;
    g_state.video_height = 0;
    g_state.video_pixel_aspect = 1.0;
    g_state.video_display_width = 0;
    g_state.video_display_height = 0;
    g_state.video_display_aspect = 0.0;
    g_state.video_stereo_mode[0] = '\0';
    g_state.audio_tracks.clear();
    g_state.subtitle_tracks.clear();
    g_state.fps = 0.0;
    g_state.video_texture = 0;
    g_state.video_codec[0] = '\0';
    g_state.file_name[0] = '\0';

    publish_state_snapshot();
    app_log("media", "Playback stopped by controller");

    return true;
}

uint64_t media_player_get_control_revision(void)
{

    return g_control_revision;
}

void media_player_seek(double seconds)
{

    if (!g_mpv || !g_state.loaded)
    {

        return;
    }

    media_player_discard_analysis_readbacks();
    g_force_next_render = true;

    const std::string time = std::to_string(std::max(0.0, seconds));
    const char* command[] = {"seek", time.c_str(), "absolute+exact", nullptr};

    mpv_command_async(g_mpv, 0, command);
}

void media_player_set_volume(double volume)
{

    if (!g_mpv)
    {

        return;
    }

    double value = std::clamp(volume, 0.0, 100.0);
    mpv_set_property(g_mpv, "volume", MPV_FORMAT_DOUBLE, &value);
}

void media_player_set_muted(bool muted)
{

    if (!g_mpv)
    {

        return;
    }

    int value = muted ? 1 : 0;
    mpv_set_property(g_mpv, "mute", MPV_FORMAT_FLAG, &value);
}

bool media_player_set_audio_track(int track_id)
{

    if (!g_mpv || !g_state.loaded || track_id < 0 ||
        std::none_of(g_state.audio_tracks.begin(), g_state.audio_tracks.end(),
            [track_id](const MediaTrack& track) { return track.id == track_id; }))
    {

        return false;
    }

    const std::string id = std::to_string(track_id);
    const int rc = mpv_set_property_string(g_mpv, "aid", id.c_str());
    if (rc < 0)
    {

        app_log("media", "Could not select audio track %d: %s", track_id, mpv_error_string(rc));
        return false;
    }

    refresh_track_list_cache();
    publish_state_snapshot();
    return true;
}

bool media_player_set_subtitle_track(int track_id)
{

    if (!g_mpv || !g_state.loaded)
    {

        return false;
    }

    if (track_id >= 0 && std::none_of(g_state.subtitle_tracks.begin(), g_state.subtitle_tracks.end(),
            [track_id](const MediaTrack& track) { return track.id == track_id; }))
    {

        return false;
    }

    const std::string id = track_id < 0 ? "no" : std::to_string(track_id);
    const int rc = mpv_set_property_string(g_mpv, "sid", id.c_str());
    if (rc < 0)
    {

        app_log("media", "Could not select subtitle track '%s': %s", id.c_str(), mpv_error_string(rc));
        return false;
    }

    refresh_track_list_cache();
    publish_state_snapshot();
    return true;
}

std::vector<MediaAudioOutput> media_player_get_audio_outputs(void)
{
    std::vector<MediaAudioOutput> outputs;
    if (!g_mpv) return outputs;

    mpv_node result = {};
    const int rc = mpv_get_property(g_mpv, "audio-device-list", MPV_FORMAT_NODE, &result);
    if (rc >= 0 && result.format == MPV_FORMAT_NODE_ARRAY && result.u.list)
    {

        const mpv_node_list* entries = result.u.list;

        for (int i = 0; i < entries->num; ++i)
        {

            const mpv_node& entry = entries->values[i];
            if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list) continue;

            MediaAudioOutput output;
            const mpv_node_list* fields = entry.u.list;

            for (int field = 0; field < fields->num; ++field)
            {

                const char* key = fields->keys && fields->keys[field] ? fields->keys[field] : "";
                const mpv_node& value = fields->values[field];

                if (value.format != MPV_FORMAT_STRING || !value.u.string) continue;
                if (std::strcmp(key, "name") == 0) output.name = value.u.string;
                else if (std::strcmp(key, "description") == 0) output.description = value.u.string;
            }

            if (!output.name.empty())
            {

                if (output.description.empty()) output.description = output.name;
                outputs.push_back(std::move(output));
            }
        }
    }
    else if (rc < 0)
    {

        app_log("media", "Could not enumerate audio outputs: %s", mpv_error_string(rc));
    }

    mpv_free_node_contents(&result);

    const bool has_auto = std::any_of(outputs.begin(), outputs.end(),
        [](const MediaAudioOutput& output) { return output.name == "auto"; });
    if (!has_auto) outputs.insert(outputs.begin(), {"auto", "System default"});
    return outputs;
}

std::string media_player_get_audio_output(void)
{
    if (!g_mpv) return "auto";
    char* value = mpv_get_property_string(g_mpv, "audio-device");
    if (!value) return "auto";
    std::string result(value);
    mpv_free(value);
    return result.empty() ? "auto" : result;
}

bool media_player_set_audio_output(const std::string& device_name)
{

    if (!g_mpv || device_name.empty()) return false;
    const int rc = mpv_set_property_string(g_mpv, "audio-device", device_name.c_str());
    if (rc < 0)
    {

        app_log("media", "Could not select audio output '%s': %s",
                device_name.c_str(), mpv_error_string(rc));
        return false;
    }

    app_log("media", "Audio output selected: %s", device_name.c_str());

    return true;
}

const MediaPlayerState& media_player_get_state(void)
{

    return g_state;
}

MediaPlayerState media_player_get_state_snapshot(void)
{

    std::lock_guard<std::mutex> lock(g_state_snapshot_mutex);
    return g_state_snapshot;
}

#else

namespace
{

MediaPlayerState g_state;
MediaPlayerState g_state_snapshot;
std::mutex g_state_snapshot_mutex;

void publish_state_snapshot(void)
{

    std::lock_guard<std::mutex> lock(g_state_snapshot_mutex);
    g_state_snapshot = g_state;
}
}

bool media_player_initialize(void)
{

    g_state = {};
    std::snprintf(g_state.error, sizeof(g_state.error),
                  "libmpv is not enabled. Configure with -DTRI_PLAYER_ENABLE_LIBMPV=ON.");
    publish_state_snapshot();
    return false;
}

void media_player_shutdown(void)
{

    g_state = {};
    publish_state_snapshot();
}

void media_player_set_logging_enabled(bool)
{
}

void media_player_update(void)
{
}

void media_player_render(int, int)
{
}

unsigned int media_player_get_source_texture(int* width, int* height)
{

    if (width) *width = 0;
    if (height) *height = 0;
    return 0;
}

void media_player_set_vr_preview_enabled(bool)
{
}

bool media_player_vr_preview_enabled(void)
{

    return false;
}

void media_player_set_vr_preview_suppressed(bool)
{
}

void media_player_set_vr_preview_view(float, float, float)
{
}

bool media_player_get_analysis_frame(unsigned char*, int, int)
{
    return false;
}

bool media_player_get_projection_frame(unsigned char*, int, int)
{
    return false;
}

bool media_player_analysis_readback_is_async(void)
{
    return false;
}

bool media_player_queue_analysis_readback(int, int, const MediaAnalysisFrameTag&)
{
    return false;
}

bool media_player_take_analysis_frame(unsigned char*, size_t, MediaAnalysisFrameTag*)
{
    return false;
}

void media_player_discard_analysis_readbacks(void)
{
}

void media_player_report_swap(void)
{
}

bool media_player_open(const std::filesystem::path&)
{

    return false;
}

void media_player_set_paused(bool)
{
}

bool media_player_stop(void)
{
    return false;
}

uint64_t media_player_get_control_revision(void)
{

    return 0;
}

void media_player_seek(double)
{
}

void media_player_set_volume(double)
{
}

void media_player_set_muted(bool)
{
}

std::vector<MediaAudioOutput> media_player_get_audio_outputs(void)
{
    return {};
}

std::string media_player_get_audio_output(void)
{
    return "auto";
}

bool media_player_set_audio_output(const std::string&)
{
    return false;
}

bool media_player_set_audio_track(int)
{
    return false;
}

bool media_player_set_subtitle_track(int)
{
    return false;
}

const MediaPlayerState& media_player_get_state(void)
{

    return g_state;
}

MediaPlayerState media_player_get_state_snapshot(void)
{

    std::lock_guard<std::mutex> lock(g_state_snapshot_mutex);
    return g_state_snapshot;
}

#endif