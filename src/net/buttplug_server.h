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

// Callbacks execute on an IXWebSocket worker thread. Consumers must hand off
// device work to their own worker/queue and must not block this callback.
struct Callbacks
{
    std::function<void()> on_connected;
    std::function<void()> on_disconnected;
    std::function<void(double position, int duration_ms)> on_linear;
    std::function<void()> on_stop;
};

// Starts the captured Buttplug MessageVersion 3 endpoint on loopback only.
// IPv4 and IPv6 are attempted independently so localhost can resolve either way.
// Returns true when at least one loopback listener is available.
bool start(std::uint16_t port = kDefaultPort, std::string* error = nullptr);
void stop();

State get_state();
bool is_running();
bool is_connected();
std::uint16_t get_port();
std::string get_error();

void set_callbacks(Callbacks callbacks);

} // namespace buttplug_server

#endif // TRI_PLAYER_BUTTPLUG_SERVER_H
