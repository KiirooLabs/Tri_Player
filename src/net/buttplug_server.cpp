/*
 * Tri_Player - Local Buttplug WebSocket server.
 *
 * Implements the application's loopback-only Buttplug protocol endpoint,
 * handles the client handshake and supported messages, and reports connection,
 * LinearCmd, and stop events through registered callbacks.
 *
 * Notes:
 * - WebSocket callbacks execute on networking worker threads; consumers must
 *   hand off device work rather than performing blocking BLE operations there.
 * - The server is intended for local clients and binds to loopback interfaces.
 */
#include "net/buttplug_server.h"

#include "core/log.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef TARGET_DEVICE_NAME
#define TARGET_DEVICE_NAME "KEON2"
#endif

namespace
{

    using json = nlohmann::json;

    constexpr int kButtplugMessageVersion = 3;
    constexpr int kButtplugErrorInit = 1;
    constexpr int kButtplugErrorMessage = 3;
    constexpr int kButtplugErrorDevice = 4;

    std::mutex g_server_mutex;
    std::vector<std::unique_ptr<ix::WebSocketServer>> g_servers;
    std::mutex g_client_mutex;
    std::string g_active_client_id;
    bool g_handshake_complete = false;
    std::mutex g_callbacks_mutex;
    buttplug_server::Callbacks g_callbacks;
    std::mutex g_error_mutex;
    std::string g_error;
    std::atomic<buttplug_server::State> g_state{buttplug_server::State::Stopped};
    std::atomic<std::uint16_t> g_port{0};
    std::atomic<bool> g_stopping{false};

    void set_error(const std::string& error)
    {

        {

            std::lock_guard<std::mutex> lock(g_error_mutex);
            g_error = error;
        }

        app_log("bp", "%s", error.c_str());
    }

    void clear_error()
    {

        std::lock_guard<std::mutex> lock(g_error_mutex);
        g_error.clear();
    }

    buttplug_server::Callbacks callbacks_copy()
    {

        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        return g_callbacks;
    }

    void emit_connected()
    {

        auto callbacks = callbacks_copy();
        
        if (callbacks.on_connected)
        {

            try { callbacks.on_connected(); }
            catch (...) { app_log("bp", "Connection callback threw an exception"); }
        }
    }

    void emit_disconnected()
    {

        auto callbacks = callbacks_copy();
        
        if (callbacks.on_stop)
        {

            try { callbacks.on_stop(); }
            catch (...) { app_log("bp", "Stop callback threw an exception during disconnect"); }
        }
        if (callbacks.on_disconnected)
        {

            try { callbacks.on_disconnected(); }
            catch (...) { app_log("bp", "Disconnection callback threw an exception"); }
        }
    }

    void emit_stop()
    {

        auto callbacks = callbacks_copy();
        
        if (callbacks.on_stop)
        {

            try { callbacks.on_stop(); }
            catch (...) { app_log("bp", "Stop callback threw an exception"); }
        }
    }

    void emit_linear(double position, int duration_ms)
    {

        auto callbacks = callbacks_copy();
        
        if (callbacks.on_linear)
        {

            try { callbacks.on_linear(position, duration_ms); }
            catch (...) { app_log("bp", "Linear callback threw an exception"); }
        }
    }

    json message_id(const json& payload)
    {

        const auto it = payload.find("Id");
        
        if (it == payload.end() || (!it->is_number_unsigned() && !it->is_number_integer()))
        {

            return 0;
        }

        return *it;
    }

    json make_ok(const json& id)
    {

        return json{{"Ok", {{"Id", id}}}};
    }

    json make_error(const json& id, const std::string& message, int code)
    {

        return json{{"Error", {{"Id", id}, {"ErrorMessage", message}, {"ErrorCode", code}}}};
    }

    json make_device_descriptor()
    {

        const std::string display_name = TARGET_DEVICE_NAME;
        
        return json{
            {"DeviceName", "Simulated Stroker"},
            {"DeviceDisplayName", display_name},
            {"DeviceIndex", 0},
            {"DeviceMessageTimingGap", 100},
            {"DeviceMessages", {
                {"LinearCmd", json::array({
                    json{{"ActuatorType", "Position"},
                        {"FeatureDescriptor", "Linear Axis"},
                        {"StepCount", 1000}}
                })},
                {"ScalarCmd", json::array({
                    json{{"ActuatorType", "Position"},
                        {"FeatureDescriptor", "Linear Axis"},
                        {"StepCount", 1000}}
                })},
                {"StopDeviceCmd", json::object()}
            }}
        };
    }

    bool client_is_active(const std::string& client_id)
    {

        std::lock_guard<std::mutex> lock(g_client_mutex);
        
        return !g_active_client_id.empty() && g_active_client_id == client_id;
    }

    bool handshake_is_complete(const std::string& client_id)
    {
        
        std::lock_guard<std::mutex> lock(g_client_mutex);
        
        return !g_active_client_id.empty() && g_active_client_id == client_id && g_handshake_complete;
    }

    bool read_device_index(const json& payload, int& device_index)
    {

        const auto it = payload.find("DeviceIndex");
        if (it == payload.end() || !it->is_number_integer()) return false;
        device_index = it->get<int>();
        
        return device_index == 0;
    }

    bool parse_linear_vectors(const json& payload,
                            std::vector<std::pair<double, int>>& commands,
                            std::string& error)
    {

        const auto vectors_it = payload.find("Vectors");
        
        if (vectors_it == payload.end() || !vectors_it->is_array() || vectors_it->empty())
        {

            error = "LinearCmd requires a non-empty Vectors array";
            return false;
        }

        for (const auto& vector : *vectors_it)
        {

            if (!vector.is_object() || !vector.contains("Index") ||
                !vector["Index"].is_number_integer() || vector["Index"].get<int>() != 0)
            {

                error = "LinearCmd references an unsupported actuator index";
                return false;
            }

            if (!vector.contains("Position") || !vector["Position"].is_number() ||
                !vector.contains("Duration") || !vector["Duration"].is_number_integer())
            {

                error = "LinearCmd vector is missing a numeric Position or Duration";
                return false;
            }

            const double position = vector["Position"].get<double>();
            const long long duration = vector["Duration"].get<long long>();

            if (!std::isfinite(position) || position < 0.0 || position > 1.0 ||
                duration < 1 || duration > 60000)
            {

                error = "LinearCmd Position must be 0.0-1.0 and Duration must be 1-60000 ms";
                return false;
            }

            commands.emplace_back(position, static_cast<int>(duration));
        }

        return true;
    }

    void send_replies(ix::WebSocket& web_socket, const json& replies)
    {

        if (replies.empty()) return;
        web_socket.send(replies.dump());
    }

    void handle_text_message(const std::string& client_id,
                            ix::WebSocket& web_socket,
                            const std::string& text)
    {

        json incoming;
        try
        {

            incoming = json::parse(text);
        }

        catch (const std::exception& ex)
        {

            app_log("bp", "Rejected malformed JSON from Buttplug client: %s", ex.what());
            send_replies(web_socket, json::array({make_error(0, "Server received invalid JSON.", kButtplugErrorMessage)}));
            
            return;
        }

        if (!incoming.is_array())
        {

            send_replies(web_socket, json::array({make_error(0, "Buttplug WebSocket frames must contain a JSON array.", kButtplugErrorMessage)}));
            
            return;
        }

        json replies = json::array();
        
        for (const auto& envelope : incoming)
        {

            if (!envelope.is_object() || envelope.size() != 1)
            {

                replies.push_back(make_error(0, "Each Buttplug message must be a single-key object.", kButtplugErrorMessage));
                
                continue;
            }

            const auto item = envelope.begin();
            const std::string type = item.key();
            const json& payload = item.value();
            
            if (!payload.is_object())
            {

                replies.push_back(make_error(0, "Buttplug message payload must be an object.", kButtplugErrorMessage));
                
                continue;
            }
            const json id = message_id(payload);

            if (type == "RequestServerInfo")
            {

                const auto version_it = payload.find("MessageVersion");
                const auto name_it = payload.find("ClientName");
                
                if (version_it == payload.end() || !version_it->is_number_integer() ||
                    version_it->get<int>() != kButtplugMessageVersion)
                {

                    replies.push_back(make_error(id,
                        "This Tri_Player endpoint supports Buttplug MessageVersion 3.", kButtplugErrorInit));
                    app_log("bp", "Rejected RequestServerInfo with unsupported MessageVersion");
                    
                    continue;
                }

                if (name_it == payload.end() || !name_it->is_string() || name_it->get<std::string>().empty())
                {

                    replies.push_back(make_error(id, "RequestServerInfo requires a ClientName.", kButtplugErrorInit));
                    
                    continue;
                }

                bool newly_handshaken = false;
                {

                    std::lock_guard<std::mutex> lock(g_client_mutex);
                    if (g_active_client_id != client_id) continue;
                    newly_handshaken = !g_handshake_complete;
                    g_handshake_complete = true;
                }

                g_state.store(buttplug_server::State::Connected);
                if (newly_handshaken) emit_connected();
                replies.push_back(json{{"ServerInfo", {
                    {"Id", id},
                    {"ServerName", "Intiface Server"},
                    {"MessageVersion", kButtplugMessageVersion},
                    {"MaxPingTime", 0}
                }}});
                app_log("bp", "Buttplug handshake accepted: client=%s version=3", name_it->get<std::string>().c_str());
                continue;
            }

            if (!handshake_is_complete(client_id))
            {

                replies.push_back(make_error(id, "RequestServerInfo must complete before other messages.", kButtplugErrorInit));
                
                continue;
            }

            if (type == "RequestDeviceList")
            {

                replies.push_back(json{{"DeviceList", {
                    {"Id", id},
                    {"Devices", json::array({make_device_descriptor()})}
                }}});
            }
            else if (type == "StartScanning" || type == "StopScanning" || type == "Ping")
            {

                replies.push_back(make_ok(id));
                if (type == "StartScanning") app_log("bp", "Client requested StartScanning");
                if (type == "StopScanning") app_log("bp", "Client requested StopScanning");
            }
            else if (type == "LinearCmd")
            {

                int device_index = -1;
                
                if (!read_device_index(payload, device_index))
                {

                    replies.push_back(make_error(id, "LinearCmd references an unknown DeviceIndex.", kButtplugErrorDevice));
                    continue;
                }
                std::vector<std::pair<double, int>> commands;
                std::string error;
                
                if (!parse_linear_vectors(payload, commands, error))
                {

                    replies.push_back(make_error(id, error, kButtplugErrorDevice));
                    continue;
                }
                
                replies.push_back(make_ok(id));
                
                for (const auto& command : commands)
                {

                    app_log("bp", "LinearCmd device=%d position=%.3f duration=%dms",
                            device_index, command.first, command.second);
                    emit_linear(command.first, command.second);
                }
            }
            else if (type == "ScalarCmd")
            {

                int device_index = -1;
                const auto scalars_it = payload.find("Scalars");

                if (!read_device_index(payload, device_index) ||
                    scalars_it == payload.end() || !scalars_it->is_array())
                {

                    replies.push_back(make_error(id, "ScalarCmd has an invalid device or Scalars array.", kButtplugErrorDevice));
                    
                    continue;
                }

                replies.push_back(make_ok(id));
                app_log("bp", "ScalarCmd acknowledged (not present in FapTap capture; not routed in Phase 5)");
            }
            else if (type == "StopDeviceCmd")
            {

                int device_index = -1;
                
                if (!read_device_index(payload, device_index))
                {

                    replies.push_back(make_error(id, "StopDeviceCmd references an unknown DeviceIndex.", kButtplugErrorDevice));
                    
                    continue;
                }
                
                replies.push_back(make_ok(id));
                
                app_log("bp", "StopDeviceCmd device=%d", device_index);
                
                emit_stop();
            }
            else if (type == "StopAllDevices")
            {

                replies.push_back(make_ok(id));
                
                app_log("bp", "StopAllDevices received");
                
                emit_stop();
            }
            else
            {

                replies.push_back(make_error(id, "Unsupported Buttplug message: " + type, kButtplugErrorMessage));
                app_log("bp", "Unsupported Buttplug message: %s", type.c_str());
            }
        }

        send_replies(web_socket, replies);
    }

    void handle_client_event(const std::shared_ptr<ix::ConnectionState>& connection_state,
                            ix::WebSocket& web_socket,
                            const ix::WebSocketMessagePtr& message)
    {

        if (!connection_state || !message) return;
        const std::string client_id = connection_state->getId();

        if (message->type == ix::WebSocketMessageType::Open)
        {

            bool accepted = false;
            {

                std::lock_guard<std::mutex> lock(g_client_mutex);
                if (g_active_client_id.empty())
                {

                    g_active_client_id = client_id;
                    g_handshake_complete = false;
                    accepted = true;
                }
                else if (g_active_client_id == client_id)
                {

                    accepted = true;
                }
            }

            if (!accepted)
            {

                app_log("bp", "Rejected a second simultaneous Buttplug client connection");
                web_socket.close(1008, "Tri_Player supports one Buttplug client at a time");
                
                return;
            }

            app_log("bp", "Buttplug WebSocket opened from %s; waiting for RequestServerInfo",
                    connection_state->getRemoteIp().c_str());
            return;
        }

        if (message->type == ix::WebSocketMessageType::Close)
        {

            bool was_active = false;
            bool had_handshake = false;
            {

                std::lock_guard<std::mutex> lock(g_client_mutex);
                if (g_active_client_id == client_id)
                {

                    g_active_client_id.clear();
                    had_handshake = g_handshake_complete;
                    g_handshake_complete = false;
                    was_active = true;
                }
            }
            if (was_active)
            {

                g_state.store(g_stopping.load() ? buttplug_server::State::Stopped : buttplug_server::State::Listening);
                app_log("bp", "Buttplug client disconnected");
                if (had_handshake) emit_disconnected();
            }

            return;
        }

        if (message->type == ix::WebSocketMessageType::Error)
        {

            app_log("bp", "WebSocket client transport error: %s", message->errorInfo.reason.c_str());

            return;
        }

        if (message->type != ix::WebSocketMessageType::Message)
        {

            return;
        }

        if (!client_is_active(client_id)) return;
        if (message->binary)
        {

            send_replies(web_socket, json::array({make_error(0, "Buttplug JSON WebSocket messages must be text frames.", kButtplugErrorMessage)}));
            
            return;
        }
        handle_text_message(client_id, web_socket, message->str);
    }

    void configure_server(ix::WebSocketServer& server)
    {

        server.disablePerMessageDeflate();
        server.setOnClientMessageCallback(
            [](std::shared_ptr<ix::ConnectionState> connection_state,
            ix::WebSocket& web_socket,
            const ix::WebSocketMessagePtr& message)
            {
                handle_client_event(connection_state, web_socket, message);
            });
    }

}

namespace buttplug_server
{

    bool start(std::uint16_t port, std::string* error)
    {

        if (error) error->clear();
        std::lock_guard<std::mutex> lock(g_server_mutex);
        const State current_state = g_state.load();
        
        if (current_state == State::Listening || current_state == State::Connected)
        {

            if (g_port.load() == port) return true;
            if (error) *error = "The Buttplug server is already running on a different port.";
            
            return false;
        }

        g_state.store(State::Stopped);
        g_port.store(0);
        g_stopping.store(false);
        clear_error();

        auto ipv4 = std::make_unique<ix::WebSocketServer>(static_cast<int>(port), "127.0.0.1", 5, 1);
        configure_server(*ipv4);
        const auto ipv4_result = ipv4->listen();

        auto ipv6 = std::make_unique<ix::WebSocketServer>(static_cast<int>(port), "::1", 5, 1, 3, AF_INET6);
        configure_server(*ipv6);
        const auto ipv6_result = ipv6->listen();

        if (!ipv4_result.first && !ipv6_result.first)
        {

            const std::string message = "Could not listen on 127.0.0.1 or ::1 port " +
                std::to_string(port) + ". Intiface Central or another service may already own this port. IPv4: " +
                ipv4_result.second + "; IPv6: " + ipv6_result.second;
            set_error(message);
            g_state.store(State::Error);
            if (error) *error = message;
            
            return false;
        }

        if (ipv4_result.first)
        {

            ipv4->start();
            g_servers.push_back(std::move(ipv4));
            app_log("bp", "Listening on ws://127.0.0.1:%u/", static_cast<unsigned int>(port));
        }
        else
        {

            app_log("bp", "IPv4 loopback bind unavailable on port %u: %s",
                    static_cast<unsigned int>(port), ipv4_result.second.c_str());
        }

        if (ipv6_result.first)
        {

            ipv6->start();
            g_servers.push_back(std::move(ipv6));
            app_log("bp", "Listening on ws://[::1]:%u/", static_cast<unsigned int>(port));
        }
        else
        {
            
            app_log("bp", "IPv6 loopback bind unavailable on port %u: %s",
                    static_cast<unsigned int>(port), ipv6_result.second.c_str());
        }

        g_port.store(port);
        g_state.store(State::Listening);

        app_log("bp", "Buttplug MessageVersion 3 server started on loopback port %u",
                static_cast<unsigned int>(port));
        return true;
    }

    void stop()
    {
        std::lock_guard<std::mutex> lock(g_server_mutex);
        
        if (g_servers.empty())
        {

            if (g_state.load() != State::Error) g_state.store(State::Stopped);
            return;
        }

        g_stopping.store(true);
        app_log("bp", "Stopping Buttplug server");

        for (auto& server : g_servers)
        {

            if (server)
            {

                server->stop();
            }
        }
        g_servers.clear();
        app_log("bp", "Buttplug server listeners stopped and joined");

        bool had_handshaken_client = false;
        {

            std::lock_guard<std::mutex> client_lock(g_client_mutex);
            had_handshaken_client = !g_active_client_id.empty() && g_handshake_complete;
            g_active_client_id.clear();
            g_handshake_complete = false;
        }

        if (had_handshaken_client) emit_disconnected();

        g_port.store(0);
        g_state.store(State::Stopped);
        g_stopping.store(false);
    }

    State get_state()
    {

        return g_state.load();
    }

    bool is_running()
    {

        const State state = g_state.load();
        
        return state == State::Listening || state == State::Connected;
    }

    bool is_connected()
    {

        return g_state.load() == State::Connected;
    }

    std::uint16_t get_port()
    {

        return g_port.load();
    }

    std::string get_error()
    {

        std::lock_guard<std::mutex> lock(g_error_mutex);
        return g_error;
    }

    void set_callbacks(Callbacks callbacks)
    {

        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        g_callbacks = std::move(callbacks);
    }

}
