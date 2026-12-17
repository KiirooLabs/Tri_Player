/*
 * Tri_Player - Funscript playback and video-driven device analysis.
 *
 * Loads the funscript associated with the current video, follows the media
 * playback clock for Keon 2 script motion, and shares the resulting position
 * with the auxiliary device engines. Also processes video frames for the
 * PowerShot video-analysis output.
 *
 * Notes:
 * - Playback and image-analysis work runs on worker threads; keep OpenGL
 *   readback and render-context operations on their owning thread.
 * - Live Buttplug input has priority over media-clock and PowerShot analysis
 *   output; video analysis is suspended while live input owns the device.
 * - PowerBlow follows funscript positions only while local media is actively
 *   playing and is released when playback is paused or stopped.
 */
#include "app/script_playback.h"
#include "core/log.h"

#include "core/funscript.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "devices/powershot/powershot_engine.h"
#include "media/media_player.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <exception>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{

    Funscript g_script = {};
    
    bool g_script_loaded = false;
    bool g_previous_playing = false;
    bool g_previous_media_loaded = false;
    
    int64_t g_previous_media_ms = -1;
    
    std::mutex g_script_mutex;
    std::thread g_playback_thread;
    std::atomic<bool> g_playback_stop = false;
    std::atomic<bool> g_live_input_active = false;
    std::atomic<bool> g_manual_control_active = false;
    std::mutex g_device_output_mutex;

    struct AnalysisFrame
    {

        std::vector<unsigned char> pixels;
        int64_t frame_index = -1;
        double media_seconds = 0.0;
        double fps = 30.0;
    };

    std::mutex g_analysis_mutex;
    std::condition_variable g_analysis_cv;
    std::thread g_analysis_thread;
    std::atomic<bool> g_analysis_stop = false;
    AnalysisFrame g_pending_analysis;
    
    bool g_analysis_pending = false;
    bool g_analysis_off_requested = false;
    bool g_analysis_active = false;
    int g_last_ps_motor1 = -1;
    int g_last_ps_motor2 = -1;
    float g_skin_centroid_history[3] = {};
    int g_skin_history_count = 0;
    int g_skin_history_next = 0;
    
    int64_t g_last_analysis_frame = -1;
    std::chrono::steady_clock::time_point g_last_analysis_time = {};
    
    char g_status[256] = "No script loaded";

    int script_position_at(int64_t media_ms)
    {

        if (!g_script.actions || g_script.count == 0)
        {

            return 100;
        }

        if (media_ms <= static_cast<int64_t>(g_script.actions[0].at))
        {

            return g_script.actions[0].pos;
        }

        for (size_t i = 1; i < g_script.count; ++i)
        {

            const FunscriptAction& a = g_script.actions[i - 1];
            const FunscriptAction& b = g_script.actions[i];
            if (media_ms <= static_cast<int64_t>(b.at))
            {

                const uint32_t span = b.at - a.at;

                if (span == 0)
                {

                    return b.pos;
                }

                const double fraction = static_cast<double>(media_ms - a.at) /
                                        static_cast<double>(span);
                return static_cast<int>(a.pos + (b.pos - a.pos) * fraction + 0.5);
            }
        }

        return g_script.actions[g_script.count - 1].pos;
    }

    bool is_skin_pixel(unsigned char r, unsigned char g, unsigned char b)
    {

        const float cb = 128.0f - 0.168736f * r - 0.331264f * g + 0.5f * b;
        const float cr = 128.0f + 0.5f * r - 0.418688f * g - 0.081312f * b;

        const int maximum = std::max({r, g, b});
        const int minimum = std::min({r, g, b});
        const float saturation = maximum > 0
            ? static_cast<float>(maximum - minimum) / static_cast<float>(maximum)
            : 0.0f;

        float hue = 0.0f;
        if (maximum != minimum)
        {

            if (maximum == r)
            {

                hue = 60.0f * (static_cast<float>(g) - b) / (maximum - minimum);
            }
            else if (maximum == g)
            {

                hue = 60.0f * (2.0f + (static_cast<float>(b) - r) / (maximum - minimum));
            }
            else
            {

                hue = 60.0f * (4.0f + (static_cast<float>(r) - g) / (maximum - minimum));
            }
            if (hue < 0.0f)
            {

                hue += 360.0f;
            }
        }

        const bool warm_hue = hue <= 55.0f || hue >= 330.0f;
        const bool ycbcr_skin = cb >= 68.0f && cb <= 145.0f &&
                                cr >= 120.0f && cr <= 185.0f;
        const bool hsv_skin = warm_hue && saturation >= 0.08f && saturation <= 0.86f &&
                            maximum >= 45 && r >= g * 0.88f && g >= b * 0.68f;

        const bool anime_skin = r >= 155 && g >= 100 && b >= 70 &&
                                r >= g && g >= b * 0.82f &&
                                (r - g) >= 2 && (r - g) <= 125 &&
                                (g - b) >= 2 && (g - b) <= 115;

        return (ycbcr_skin && (hsv_skin || anime_skin)) ||
            (anime_skin && warm_hue);
    }


    void reset_analysis_history(void)
    {

        g_skin_history_count = 0;
        g_skin_history_next = 0;
        g_skin_centroid_history[0] = 0.0f;
        g_skin_centroid_history[1] = 0.0f;
        g_skin_centroid_history[2] = 0.0f;
    }

    void process_analysis_frame(const AnalysisFrame& frame)
    {

        if (script_playback_live_input_active() || g_manual_control_active.load())
        {

            g_last_ps_motor1 = g_last_ps_motor2 = -1;
            reset_analysis_history();
            return;
        }

        if (!powershot_is_connected())
        {

            g_last_ps_motor1 = -1;
            g_last_ps_motor2 = -1;
            reset_analysis_history();
            return;
        }

        constexpr int frame_width = 160;
        constexpr int frame_height = 90;
        constexpr int total_pixels = frame_width * frame_height;
        constexpr int half_width = frame_width / 2;
        constexpr int half_pixels = half_width * frame_height;
        constexpr double minimum_skin_coverage = 0.02;
        constexpr double both_coverage_threshold = 0.92;
        constexpr double both_half_coverage_threshold = 0.88;
        constexpr float left_side_threshold = 0.46f;
        constexpr float right_side_threshold = 0.54f;

        if (frame.pixels.size() < static_cast<size_t>(total_pixels * 4))
        {

            return;
        }

        const auto analysis_start = std::chrono::steady_clock::now();
        
        int skin_count = 0;
        int left_skin_count = 0;
        int right_skin_count = 0;
        
        double weighted_x = 0.0;
        
        for (int y = 0; y < frame_height; ++y)
        {

            for (int x = 0; x < frame_width; ++x)
            {

                const size_t offset = (static_cast<size_t>(y) * frame_width + x) * 4;

                if (is_skin_pixel(frame.pixels[offset], frame.pixels[offset + 1], frame.pixels[offset + 2]))
                {

                    ++skin_count;
                    weighted_x += static_cast<double>(x);

                    if (x < half_width)
                    {

                        ++left_skin_count;
                    }
                    else
                    {

                        ++right_skin_count;
                    }
                }
            }
        }

        const double coverage = static_cast<double>(skin_count) / static_cast<double>(total_pixels);
        const double left_coverage = static_cast<double>(left_skin_count) / static_cast<double>(half_pixels);
        const double right_coverage = static_cast<double>(right_skin_count) / static_cast<double>(half_pixels);

        int motor1 = 0;
        int motor2 = 0;
        
        const bool full_frame_skin = coverage >= both_coverage_threshold &&
                                    left_coverage >= both_half_coverage_threshold &&
                                    right_coverage >= both_half_coverage_threshold;

        if (full_frame_skin)
        {

            motor1 = 1;
            motor2 = 1;
            reset_analysis_history();
        }
        else if (coverage >= minimum_skin_coverage)
        {

            const float centroid = static_cast<float>(weighted_x / skin_count) /
                                static_cast<float>(frame_width - 1);
            g_skin_centroid_history[g_skin_history_next] = centroid;
            g_skin_history_next = (g_skin_history_next + 1) % 3;
            if (g_skin_history_count < 3)
            {

                ++g_skin_history_count;
            }

            float smoothed_centroid = 0.0f;

            for (int i = 0; i < g_skin_history_count; ++i)
            {

                smoothed_centroid += g_skin_centroid_history[i];
            }

            smoothed_centroid /= static_cast<float>(g_skin_history_count);

            if (smoothed_centroid < left_side_threshold)
            {

                motor1 = 1;
            }
            else if (smoothed_centroid > right_side_threshold)
            {

                motor2 = 1;
            }
            else
            {

                motor1 = 1;
                motor2 = 1;
            }
        }
        else
        {

            reset_analysis_history();
        }

        const double analysis_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - analysis_start).count();
        static auto last_analysis_log = std::chrono::steady_clock::now();
        const auto log_now = std::chrono::steady_clock::now();

        if (log_now - last_analysis_log >= std::chrono::seconds(1))
        {

            const char* selection = motor1 && motor2 ? "both" :
                                    motor1 ? "left" : motor2 ? "right" : "off";
            app_log("script", "PowerShot analysis: video_time=%.3fs frame=%lld skin_pixels=%d coverage=%.1f%% left=%.1f%% right=%.1f%% centroid_samples=%d selection=%s output=M1:%d M2:%d total=%.2fms",
                    frame.media_seconds, static_cast<long long>(frame.frame_index), skin_count,
                    coverage * 100.0, left_coverage * 100.0, right_coverage * 100.0,
                    g_skin_history_count, selection, motor1, motor2, analysis_ms);
            last_analysis_log = log_now;
        }

        if (analysis_ms >= 15.0)
        {

            app_log("script", "SLOW PowerShot analysis CPU pass: %.2fms", analysis_ms);
        }

        if (motor1 != g_last_ps_motor1 || motor2 != g_last_ps_motor2)
        {

            app_log("script", "PowerShot video output changed: M1=%d M2=%d", motor1, motor2);
            g_last_ps_motor1 = motor1;
            g_last_ps_motor2 = motor2;
        }

        {

            std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
            if (!g_live_input_active.load() && !g_manual_control_active.load() && powershot_is_connected())
            {

                powershot_set_video_motors(motor1, motor2);
            }
        }
    }

    void request_analysis_off(void)
    {

        std::lock_guard<std::mutex> lock(g_analysis_mutex);
        g_analysis_pending = false;

        if (g_analysis_active)
        {

            g_analysis_off_requested = true;
            g_analysis_active = false;
            g_analysis_cv.notify_one();
        }
    }

    void analysis_worker(void)
    {

        app_log("script", "PowerShot analysis worker started");
        while (!g_analysis_stop.load())
        {

            AnalysisFrame frame;
            bool process_frame = false;
            bool turn_off = false;
            {

                std::unique_lock<std::mutex> lock(g_analysis_mutex);
                g_analysis_cv.wait(lock, []
                {

                    return g_analysis_stop.load() || g_analysis_pending || g_analysis_off_requested;
                });
                if (g_analysis_stop.load())
                {

                    break;
                }
                if (g_analysis_off_requested)
                {

                    g_analysis_off_requested = false;
                    turn_off = true;
                }
                else if (g_analysis_pending)
                {

                    frame = std::move(g_pending_analysis);
                    g_pending_analysis = {};
                    g_analysis_pending = false;
                    process_frame = true;
                }
            }

            if (turn_off)
            {

                {

                    std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
                    if (!g_live_input_active.load() && !g_manual_control_active.load() && powershot_is_connected())
                    {

                        powershot_set_video_motors(0, 0);
                    }
                }

                g_last_ps_motor1 = 0;
                g_last_ps_motor2 = 0;
                reset_analysis_history();
                continue;
            }
            if (process_frame)
            {

                process_analysis_frame(frame);
            }
        }

        if (powershot_is_connected())
        {

            powershot_set_video_motors(0, 0);
        }

        app_log("script", "PowerShot analysis worker stopped");
    }

    void submit_analysis_frame(const unsigned char* pixels, size_t byte_count,
                            int64_t frame_index, double media_seconds, double fps)
    {

        std::lock_guard<std::mutex> lock(g_analysis_mutex);

        if (g_analysis_stop.load())
        {

            return;
        }

        g_pending_analysis.pixels.assign(pixels, pixels + byte_count);
        g_pending_analysis.frame_index = frame_index;
        g_pending_analysis.media_seconds = media_seconds;
        g_pending_analysis.fps = fps;
        g_analysis_pending = true;
        g_analysis_active = true;
        g_analysis_off_requested = false;
        g_analysis_cv.notify_one();
    }

    void playback_worker(void)
    {

        app_log("script", "Media-clock playback worker started");

        while (!g_playback_stop.load())
        {

            const MediaPlayerState media = media_player_get_state_snapshot();
            const int64_t media_ms = static_cast<int64_t>(std::max(0.0, media.position_seconds) * 1000.0 + 0.5);
            const bool video_playing = media.loaded && !media.paused;
            const bool script_playing = video_playing;

            if (!g_live_input_active.load() && !g_manual_control_active.load())
            {

                std::lock_guard<std::mutex> lock(g_script_mutex);
                std::lock_guard<std::mutex> output_lock(g_device_output_mutex);

                if (!g_live_input_active.load() && !g_manual_control_active.load())
                {

                    const bool media_position_changed = media_ms != g_previous_media_ms;
                    const bool play_state_changed = script_playing != g_previous_playing;
                    const bool media_loaded_changed = media.loaded != g_previous_media_loaded;

                    if (media_position_changed || play_state_changed || media_loaded_changed)
                    {

                        keon2_clock(media_ms, script_playing ? 1 : 0);

                        if (g_script_loaded && media.loaded)
                        {

                            const int position = script_position_at(media_ms);

                            powerblow_set_keon_position(script_playing ? position : 100);
                            powershot_set_keon_position(position);
                        }
                        else
                        {

                            if (!script_playing)
                            {

                                powerblow_set_keon_position(100);
                            }

                            if (g_script_loaded && g_previous_playing)
                            {

                                powershot_set_keon_position(100);
                            }
                        }

                        g_previous_playing = script_playing;
                        g_previous_media_loaded = media.loaded;
                        g_previous_media_ms = media_ms;
                    }
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }

        app_log("script", "Media-clock playback worker stopped");
    }

    void clear_script_locked(void)
    {

        keon2_script_set(nullptr, 0);
        funscript_free(&g_script);

        g_script_loaded = false;
        g_previous_playing = false;
        g_previous_media_ms = -1;

        if (!g_live_input_active.load() && !g_manual_control_active.load())
        {

            std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
            if (!g_live_input_active.load() && !g_manual_control_active.load())
            {

                keon2_clock(0, 0);
                powerblow_set_keon_position(100);
                powershot_set_keon_position(100);
            }
        }
    }

}

bool script_playback_initialize(void)
{

    if (g_playback_thread.joinable() || g_analysis_thread.joinable())
    {

        return true;
    }

    g_playback_stop = false;
    g_analysis_stop = false;
    g_live_input_active.store(false);
    g_manual_control_active.store(false);

    try
    {

        g_analysis_thread = std::thread(analysis_worker);
        g_playback_thread = std::thread(playback_worker);
    }
    catch (...)
    {

        g_playback_stop = true;
        g_analysis_stop = true;
        g_analysis_cv.notify_all();

        if (g_playback_thread.joinable())
        {

            g_playback_thread.join();
        }
        if (g_analysis_thread.joinable())
        {

            g_analysis_thread.join();
        }

        app_log("script", "Failed to start playback/analysis worker threads");

        return false;
    }

    app_log("script", "Playback scheduling and video analysis moved to dedicated workers");
    return true;
}

static std::string path_to_utf8(const std::filesystem::path& path)
{

    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

static bool load_for_video_impl(const std::filesystem::path& video_path)
{

    if (video_path.empty())
    {

        {

            std::lock_guard<std::mutex> lock(g_script_mutex);
            clear_script_locked();
        }

        request_analysis_off();

        std::snprintf(g_status, sizeof(g_status), "No video");

        return false;
    }

    std::filesystem::path script_path = video_path;
    script_path.replace_extension(".funscript");

    std::error_code ec;
    if (!std::filesystem::exists(script_path, ec) || ec)
    {

        {

            std::lock_guard<std::mutex> lock(g_script_mutex);
            clear_script_locked();
        }

        request_analysis_off();
        std::snprintf(g_status, sizeof(g_status), "Not found");

        app_log("script", "No .funscript sidecar found: %s", path_to_utf8(script_path).c_str());

        return false;
    }

    Funscript loaded = {};
    char error[192] = {};

    const std::string path_string = path_to_utf8(script_path);

    if (funscript_load(path_string.c_str(), &loaded, error, sizeof(error)) != 0)
    {

        {

            std::lock_guard<std::mutex> lock(g_script_mutex);
            clear_script_locked();
        }

        request_analysis_off();
        std::snprintf(g_status, sizeof(g_status), "Load failed");

        app_log("script", "funscript_load failed: %s", error);

        return false;
    }

    {

        std::lock_guard<std::mutex> lock(g_script_mutex);

        clear_script_locked();

        if (keon2_script_set(loaded.actions, loaded.count) != 0)
        {

            funscript_free(&loaded);
            std::snprintf(g_status, sizeof(g_status), "Load failed");
            return false;
        }

        g_script = loaded;
        g_script_loaded = true;
        g_previous_media_ms = -1;
    }

    request_analysis_off();

    std::snprintf(g_status, sizeof(g_status), "Loaded");

    app_log("script", "Funscript loaded: %s actions=%zu", path_to_utf8(script_path).c_str(), loaded.count);

    return true;
}

bool script_playback_load_for_video(const std::filesystem::path& video_path)
{

    try
    {

        return load_for_video_impl(video_path);
    }
    catch (const std::exception& exception)
    {

        app_log("script", "Funscript load aborted by an exception: %s", exception.what());
        std::snprintf(g_status, sizeof(g_status), "Load failed");

        return false;
    }
}

void script_playback_update_analysis(void)
{

    constexpr int frame_width = 160;
    constexpr int frame_height = 90;

    static std::vector<unsigned char> frame(frame_width * frame_height * 4);
    const MediaPlayerState& media = media_player_get_state();

    static bool s_powershot_was_connected = false;
    const bool powershot_connected = powershot_is_connected();

    if (powershot_connected != s_powershot_was_connected)
    {

        app_log("script", "PowerShot %s; %s", powershot_connected ? "connected" : "disconnected",
                powershot_connected ? "video analysis can start" : "video analysis stopped, pending readbacks discarded");
        s_powershot_was_connected = powershot_connected;
    }

    if (!media.loaded || media.paused || script_playback_live_input_active() || g_manual_control_active.load())
    {

        request_analysis_off();
        media_player_discard_analysis_readbacks();
        g_last_analysis_frame = -1;
        g_last_analysis_time = {};
        return;
    }

    if (!powershot_connected)
    {

        media_player_discard_analysis_readbacks();
        return;
    }

    const bool async_readback = media_player_analysis_readback_is_async();
    if (async_readback)
    {

        MediaAnalysisFrameTag ready_tag;
        if (media_player_take_analysis_frame(frame.data(), frame.size(), &ready_tag))
        {

            submit_analysis_frame(frame.data(), frame.size(), ready_tag.frame_index,
                                  ready_tag.media_seconds, ready_tag.fps);
        }
    }

    const double frame_rate = media.fps > 0.0 ? media.fps : 30.0;
    const int64_t frame_index = static_cast<int64_t>(std::llround(media.position_seconds * frame_rate));
    const auto now = std::chrono::steady_clock::now();

    if (frame_index == g_last_analysis_frame ||
        now - g_last_analysis_time < std::chrono::milliseconds(200))
    {

        return;
    }

    g_last_analysis_frame = frame_index;
    g_last_analysis_time = now;

    if (async_readback)
    {

        MediaAnalysisFrameTag tag;
        tag.frame_index = frame_index;
        tag.media_seconds = media.position_seconds;
        tag.fps = frame_rate;
        if (!media_player_queue_analysis_readback(frame_width, frame_height, tag))
        {

            static auto last_queue_log = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - last_queue_log >= std::chrono::seconds(1))
            {

                app_log("script", "PowerShot analysis readback not queued at video_time=%.3fs (all slots busy or unavailable)",
                        media.position_seconds);
                last_queue_log = std::chrono::steady_clock::now();
            }
        }

        return;
    }

    const auto readback_start = std::chrono::steady_clock::now();

    if (!media_player_get_analysis_frame(frame.data(), frame_width, frame_height))
    {

        static auto last_unavailable_log = std::chrono::steady_clock::now();

        if (std::chrono::steady_clock::now() - last_unavailable_log >= std::chrono::seconds(1))
        {

            app_log("script", "PowerShot analysis frame unavailable at video_time=%.3fs", media.position_seconds);
            last_unavailable_log = std::chrono::steady_clock::now();
        }

        return;
    }

    const double readback_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - readback_start).count();
    static auto last_readback_log = std::chrono::steady_clock::now();

    if (readback_ms >= 8.0 && std::chrono::steady_clock::now() - last_readback_log >= std::chrono::milliseconds(500))
    {

        app_log("script", "SLOW PowerShot frame readback on render thread: %.2fms", readback_ms);
        last_readback_log = std::chrono::steady_clock::now();
    }

    submit_analysis_frame(frame.data(), frame.size(), frame_index,
                          media.position_seconds, frame_rate);
}

void script_playback_shutdown(void)
{

    g_playback_stop = true;
    g_analysis_stop = true;
    g_analysis_cv.notify_all();
    
    if (g_playback_thread.joinable())
    {

        g_playback_thread.join();
    }

    if (g_analysis_thread.joinable())
    {

        g_analysis_thread.join();
    }

    {

        std::lock_guard<std::mutex> lock(g_script_mutex);
        clear_script_locked();
    }

    g_live_input_active.store(false);
    g_manual_control_active.store(false);
    powershot_set_video_motors(0, 0);
    std::snprintf(g_status, sizeof(g_status), "No script loaded");
}

void script_playback_set_live_input_active(bool active)
{

    const bool previous = g_live_input_active.exchange(active);
    if (previous == active) return;

    {

        std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
    }

    if (previous && !active)
    {

        std::lock_guard<std::mutex> lock(g_script_mutex);
        g_previous_media_ms = -1;
    }
    if (active)
    {

        request_analysis_off();
    }
}

void script_playback_set_manual_control_active(bool active)
{

    const bool previous = g_manual_control_active.exchange(active);
    if (previous == active) return;

    {

        std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
    }

    if (active)
    {

        request_analysis_off();
    }
    else
    {

        std::lock_guard<std::mutex> lock(g_script_mutex);
        g_previous_media_ms = -1;
    }
}

bool script_playback_live_input_active(void)
{

    return g_live_input_active.load();
}

const char* script_playback_status(void)
{

    return g_status;
}
