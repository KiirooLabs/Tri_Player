/*
 * net/buttplug_server.h - Loopback WebSocket server implementing the app's Buttplug endpoint.
 *
 * DESIGN / WHY THIS IS A LOCAL SERVER
 * ----------------------------------
 * External interactive software connects to Tri_Player as a Buttplug device server.
 * The server is bound only to 127.0.0.1 and/or ::1, not to a LAN/public interface,
 * because the endpoint is intended for local applications on the same machine.
 * Protocol parsing/handshake lives here; actual BLE device ownership remains in the
 * device engines and live_input worker.
 *
 * TYPES
 * -----
 * kDefaultPort is the normal local WebSocket port. State distinguishes Stopped,
 * Listening, Connected, and Error so a listener being available is not confused with
 * a completed client handshake.
 *
 * Callbacks contains notifications for connection lifecycle, LinearCmd position and
 * duration, and StopDevice/StopAllDevices. The callbacks execute on an IXWebSocket
 * worker thread. They must enqueue/hand off work and return quickly; never perform BLE
 * I/O or block waiting for a device from inside one of these callbacks.
 *
 * PUBLIC FUNCTIONS
 * ----------------
 * start(port, error)
 *   Starts the captured Buttplug MessageVersion 3 endpoint. IPv4 and IPv6 loopback
 *   listeners are attempted independently; start succeeds when at least one binds.
 *   If neither can bind, it returns false with an explanation (often a port conflict).
 *
 * stop()
 *   Stops listeners, joins their worker/accept threads through the server library,
 *   clears active client/handshake state, and emits a disconnect notification when
 *   an established client was connected. Do not call a blocking wait after stop().
 *
 * get_state(), is_running(), is_connected(), and get_port()
 *   Read the atomic server state, whether either listener is active, whether a client
 *   handshake completed, and the active listening port.
 *
 * get_error()
 *   Returns a copy of the last server error text.
 *
 * set_callbacks(callbacks)
 *   Replaces the callback bundle under synchronization. Register callbacks before
 *   accepting live commands and unregister them before destroying their consumers.
 *
 * THREADING CONTRACT
 * ------------------
 * Socket callbacks are not UI callbacks. The live_input module converts them to
 * queued events consumed by its own worker. Maintain that handoff boundary so the
 * WebSocket service never owns device timing or transport operations.
 */
#ifndef TRI_PLAYER_BUTTPLUG_SERVER_H
#define TRI_PLAYER_BUTTPLUG_SERVER_H

#include <cstdint>
#include <functional>
#include <string>

namespace buttplug_server
{

constexpr std::uint16_t kDefaultPort = 12345;

enum class State
{
    Stopped,
    Listening,
    Connected,
    Error
};

struct Callbacks
{
    std::function<void()> on_connected;
    std::function<void()> on_disconnected;
    std::function<void(double position, int duration_ms)> on_linear;
    std::function<void()> on_stop;
};

bool start(std::uint16_t port = kDefaultPort, std::string* error = nullptr);
void stop();

State get_state();
bool is_running();
bool is_connected();
std::uint16_t get_port();
std::string get_error();

void set_callbacks(Callbacks callbacks);

}

#endif
