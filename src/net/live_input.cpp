/*
 * Tri_Player - Live Buttplug device-control bridge.
 *
 * Converts incoming Buttplug position commands into timed Keon 2 movement,
 * tracks live-control state, coordinates the auxiliary devices' position
 * inputs, and arbitrates live commands against funscript playback.
 *
 * Notes:
 * - Network callbacks enqueue events for a dedicated worker; they do not drive
 *   BLE hardware directly.
 * - Initialize after the device engines and shut down before they are stopped.
 */
#include "net/live_input.h"

#include "app/script_playback.h"
#include "core/log.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "devices/powershot/powershot_engine.h"
#include "net/buttplug_server.h"
#include "ble/ble_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace
{

    using Clock = std::chrono::steady_clock;

    constexpr auto kWorkerPeriod = std::chrono::milliseconds(4);
    constexpr auto kCommandTimeout = std::chrono::milliseconds(2500);

    struct Event
    {

        enum class Type
        {

            Connected,
            Disconnected,
            Linear,
            Stop
        };

        Type type = Type::Stop;
        double position = 1.0;
        int duration_ms = 1;
        Clock::time_point received_at = Clock::now();
    };

    std::mutex g_mutex;
    std::condition_variable g_condition;
    std::deque<Event> g_events;
    std::thread g_worker;
    std::atomic<bool> g_running{false};
    std::atomic<bool> g_accept_callbacks{false};
    std::atomic<bool> g_connected{false};
    std::atomic<bool> g_active{false};
    std::atomic<bool> g_manual_override_active{false};
    std::mutex g_device_output_mutex;
    std::atomic<bool> g_keon_connected{false};
    std::atomic<int> g_position{100};
    std::atomic<int> g_target_position{100};
    std::atomic<std::uint64_t> g_commands_received{0};
    std::atomic<int> g_latency_trim_ms{0};

    void enqueue_event(Event event)
    {

        if (!g_accept_callbacks.load() ||
            (event.type == Event::Type::Linear && g_manual_override_active.load()))
        {

            return;
        }

        {

            std::lock_guard<std::mutex> lock(g_mutex);

            if (!g_accept_callbacks.load() ||
                (event.type == Event::Type::Linear && g_manual_override_active.load()))
            {

                return;
            }

            g_events.push_back(std::move(event));
        }

        g_condition.notify_one();
    }

    int position_from_normalized(double value)
    {

        if (!std::isfinite(value))
        {

            return 100;
        }

        const double clamped = std::clamp(value, 0.0, 1.0);
        return std::clamp(static_cast<int>(std::lround(clamped * 100.0)), 0, 100);
    }

    int interpolated_position(int start_position,
                            int target_position,
                            Clock::time_point start_time,
                            int duration_ms,
                            Clock::time_point now)
    {

        if (duration_ms <= 0 || now <= start_time)
        {

            return start_position;
        }

        const double elapsed_ms = std::chrono::duration<double, std::milli>(now - start_time).count();
        const double fraction = std::clamp(elapsed_ms / static_cast<double>(duration_ms), 0.0, 1.0);
        const double position = static_cast<double>(start_position) +
            (static_cast<double>(target_position - start_position) * fraction);
        return std::clamp(static_cast<int>(std::lround(position)), 0, 100);
    }

    void report_aux_position(int position)
    {

        const int safe_position = std::clamp(position, 0, 100);

        powerblow_set_keon_position(safe_position);
        powershot_set_keon_position(safe_position);
        powershot_set_browser_keon(safe_position, g_active.load());
    }

    void deactivate_live_input(bool was_active, const char* reason)
    {

        if (was_active)
        {

            keon2_hold();
        }

        if (was_active)
        {

            report_aux_position(100);
        }

        g_position.store(100);
        g_target_position.store(100);
        g_active.store(false);

        powershot_set_browser_keon(100, 0);
        script_playback_set_live_input_active(false);

        if (was_active)
        {

            app_log("live", "Live position control stopped: %s", reason ? reason : "unspecified");
        }
    }

    void process_linear_command(const Event& event,
                                bool& active,
                                int& segment_start_position,
                                int& segment_target_position,
                                Clock::time_point& segment_start_time,
                                int& segment_duration_ms,
                                Clock::time_point& last_command_time,
                                bool& logged_missing_keon)
    {

        if (g_manual_override_active.load()) return;

        const int target = position_from_normalized(event.position);
        const int original_duration = std::clamp(event.duration_ms, 1, 60000);
        const Clock::time_point now = event.received_at;

        g_commands_received.fetch_add(1);

        if (!ble_is_connected())
        {

            if (active)
            {

                deactivate_live_input(active, "Keon 2 disconnected during live control");
                active = false;
                last_command_time = Clock::time_point::min();
            }
            if (!logged_missing_keon)
            {

                logged_missing_keon = true;
                app_log("live", "LinearCmd received, but Keon 2 is not connected; connect it in the Devices window");
            }
            return;
        }

        logged_missing_keon = false;

        if (!active)
        {

            script_playback_set_live_input_active(true);
            keon2_script_suspend();

            const int measured_position = keon2_get_last_position();
            segment_start_position = measured_position >= 0
                ? std::clamp(measured_position, 0, 100)
                : 100;
            active = true;
            g_active.store(true);
            powershot_set_browser_keon(measured_position >= 0 ? measured_position : 100, 1);
            app_log("live", "Live position control active (first target=%d, duration=%dms)",
                    target, original_duration);
        }
        else
        {

            segment_start_position = interpolated_position(segment_start_position,
                                                            segment_target_position,
                                                            segment_start_time,
                                                            segment_duration_ms,
                                                            now);
        }

        segment_target_position = target;
        segment_start_time = now;
        segment_duration_ms = original_duration;
        last_command_time = now;
        g_target_position.store(target);

        const int timing_trim_ms = g_latency_trim_ms.load();
        const int effective_duration_ms = std::clamp(original_duration - timing_trim_ms, 1, 60000);
        const int start_position = std::clamp(segment_start_position, 0, 100);
        const int distance = keon2_position_distance(target, start_position);
        const int speed = static_cast<int>(keon2_speed_byte(distance,
                                                            static_cast<std::uint32_t>(effective_duration_ms)));

        keon2_move(target, speed);

        const int expected = interpolated_position(segment_start_position,
                                                segment_target_position,
                                                segment_start_time,
                                                segment_duration_ms,
                                                Clock::now());
        g_position.store(expected);
    }

    void worker_main()
    {
        app_log("live", "Live position worker started");

        bool active = false;
        bool logged_missing_keon = false;
        int segment_start_position = 100;
        int segment_target_position = 100;
        int segment_duration_ms = 1;

        Clock::time_point segment_start_time = Clock::now();
        Clock::time_point last_command_time = Clock::time_point::min();

        while (g_running.load())
        {

            std::deque<Event> events;
            {

                std::unique_lock<std::mutex> lock(g_mutex);
                g_condition.wait_for(lock, kWorkerPeriod, []
                {

                    return !g_events.empty() || !g_running.load();
                });
                events.swap(g_events);
            }

            std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
            if (g_manual_override_active.load())
            {

                if (active || g_active.load())
                {

                    deactivate_live_input(active, "VR manual mode took ownership");
                }
                active = false;
                last_command_time = Clock::time_point::min();
                logged_missing_keon = false;
                g_active.store(false);
            }

            for (const Event& event : events)
            {

                switch (event.type)
                {

                case Event::Type::Connected:
                    g_connected.store(true);
                    app_log("live", "Buttplug client handshake complete; waiting for position commands");
                    break;

                case Event::Type::Linear:
                    if (!g_running.load() || g_manual_override_active.load())
                    {

                        break;
                    }
                    process_linear_command(event, active,
                                        segment_start_position,
                                        segment_target_position,
                                        segment_start_time,
                                        segment_duration_ms,
                                        last_command_time,
                                        logged_missing_keon);
                    break;

                case Event::Type::Stop:
                    if (!g_manual_override_active.load())
                    {

                        deactivate_live_input(active, "site sent StopDeviceCmd / StopAllDevices");
                    }
                    active = false;
                    last_command_time = Clock::time_point::min();
                    logged_missing_keon = false;
                    break;

                case Event::Type::Disconnected:
                    g_connected.store(false);
                    if (!g_manual_override_active.load())
                    {

                        deactivate_live_input(active, "Buttplug client disconnected");
                    }
                    active = false;
                    last_command_time = Clock::time_point::min();
                    logged_missing_keon = false;
                    break;
                }
            }

            if (!g_running.load())
            {

                break;
            }

            const Clock::time_point now = Clock::now();
            if (g_manual_override_active.load())
            {

                if (active || g_active.load())
                {

                    deactivate_live_input(active, "VR manual mode took ownership");
                }
                active = false;
                last_command_time = Clock::time_point::min();
                logged_missing_keon = false;
                g_active.store(false);
                g_keon_connected.store(ble_is_connected() != 0);
            }
            else if (active && !ble_is_connected())
            {

                deactivate_live_input(active, "Keon 2 disconnected during live control");
                active = false;
                last_command_time = Clock::time_point::min();
                logged_missing_keon = false;
            }
            else if (active && last_command_time != Clock::time_point::min())
            {

                if (now - last_command_time > kCommandTimeout)
                {

                    deactivate_live_input(active, "no LinearCmd received for 2.5 seconds (safety timeout)");
                    active = false;
                    last_command_time = Clock::time_point::min();
                    logged_missing_keon = false;
                }
                else
                {

                    const int expected = interpolated_position(segment_start_position,
                                                            segment_target_position,
                                                            segment_start_time,
                                                            segment_duration_ms,
                                                            now);
                    g_position.store(expected);
                    g_keon_connected.store(ble_is_connected() != 0);
                    report_aux_position(expected);
                }
            }
            else
            {

                g_keon_connected.store(ble_is_connected() != 0);
            }
        }

        {

            std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
            deactivate_live_input(active, "live position worker shutdown");
        }
        g_connected.store(false);

        app_log("live", "Live position worker stopped");
    }

}

namespace live_input
{

    bool initialize()
    {
        if (g_worker.joinable())
        {
            return true;
        }

        g_events.clear();
        g_connected.store(false);
        g_active.store(false);
        g_manual_override_active.store(false);
        g_keon_connected.store(ble_is_connected() != 0);
        g_position.store(100);
        g_target_position.store(100);
        g_commands_received.store(0);
        g_latency_trim_ms.store(0);
        g_running.store(true);
        g_accept_callbacks.store(true);

        buttplug_server::Callbacks callbacks;
        callbacks.on_connected = []
        {

            enqueue_event(Event{Event::Type::Connected});
        };
        callbacks.on_disconnected = []
        {

            enqueue_event(Event{Event::Type::Disconnected});
        };
        callbacks.on_linear = [](double position, int duration_ms)
        {

            Event event;
            event.type = Event::Type::Linear;
            event.position = position;
            event.duration_ms = duration_ms;
            event.received_at = Clock::now();
            enqueue_event(std::move(event));
        };
        callbacks.on_stop = []
        {
            
            enqueue_event(Event{Event::Type::Stop});
        };
        buttplug_server::set_callbacks(std::move(callbacks));

        try
        {

            g_worker = std::thread(worker_main);
        }
        catch (...)
        {

            g_accept_callbacks.store(false);
            g_running.store(false);
            buttplug_server::set_callbacks({});
            app_log("live", "Failed to start live position worker");

            return false;
        }

        app_log("live", "Live position input initialized (Buttplug v3)");

        return true;
    }

    void shutdown()
    {
        g_accept_callbacks.store(false);
        buttplug_server::set_callbacks({});
        g_running.store(false);
        g_condition.notify_all();
        
        if (g_worker.joinable())
        {

            g_worker.join();
        }

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            g_events.clear();
        }

        g_connected.store(false);
        g_active.store(false);
        g_manual_override_active.store(false);
    }

    Status get_status()
    {

        Status status;
        status.connected = g_connected.load();
        status.active = g_active.load();
        status.keon_connected = g_keon_connected.load();
        status.position = g_position.load();
        status.target_position = g_target_position.load();
        status.commands_received = g_commands_received.load();

        return status;
    }

    bool is_active()
    {

        return g_active.load();
    }

    void set_manual_override_active(bool active)
    {

        const bool previous = g_manual_override_active.exchange(active);
        if (previous == active) return;

        if (active)
        {

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                g_events.erase(std::remove_if(g_events.begin(), g_events.end(), [](const Event& event)
                {

                    return event.type == Event::Type::Linear;
                }), g_events.end());
            }

            std::lock_guard<std::mutex> output_lock(g_device_output_mutex);
            if (g_active.exchange(false))
            {

                keon2_hold();
                report_aux_position(100);
                script_playback_set_live_input_active(false);
                app_log("live", "Buttplug position control yielded to VR manual mode");
            }
        }
    }

    void set_latency_trim_ms(int milliseconds)
    {

        g_latency_trim_ms.store(std::clamp(milliseconds, -200, 600));
    }

    int get_latency_trim_ms()
    {

        return g_latency_trim_ms.load();
    }

} 
