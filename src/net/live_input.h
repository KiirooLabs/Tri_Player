#ifndef TRI_PLAYER_LIVE_INPUT_H
#define TRI_PLAYER_LIVE_INPUT_H

#include <cstdint>

namespace live_input
{

struct Status
{
    bool connected = false;       // Buttplug handshake completed.
    bool active = false;          // At least one live LinearCmd is currently driving the device.
    bool keon_connected = false;
    int position = 100;           // Expected interpolated Keon position, 0..100.
    int target_position = 100;
    std::uint64_t commands_received = 0;
};

// Register the Phase 5 Buttplug callbacks and start the live position worker.
// Must be called after devices_window_init() has started the device engines.
bool initialize();

// Unregister callbacks, stop/hold live motion, release script arbitration and
// join the worker. Must be called before devices_window_shutdown().
void shutdown();

Status get_status();
bool is_active();
void set_latency_trim_ms(int milliseconds);
int get_latency_trim_ms();

} // namespace live_input

#endif // TRI_PLAYER_LIVE_INPUT_H
