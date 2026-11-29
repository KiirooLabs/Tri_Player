#include "browser/cdp_client.h"

#include "browser/chrome_launcher.h"
#include "core/log.h"
#include "browser/browser_view.h"
#include "browser/browser_capture.h"

#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{

using Json = nlohmann::json;
using ResponseCallback = std::function<void(const Json&)>;

struct OutboundCommand
{
    std::uint64_t id = 0;
    std::string method;
    Json params = Json::object();
    std::string session_id;
};

std::mutex g_mutex;
std::condition_variable g_wake;
std::queue<OutboundCommand> g_outgoing;
std::unordered_map<std::uint64_t, ResponseCallback> g_response_callbacks;
std::thread g_worker;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_running{false};
std::atomic<bool> g_connected{false};
std::atomic<bool> g_page_ready{false};
std::atomic<bool> g_loading{false};
std::atomic<int> g_page_viewport_width{1280};
std::atomic<int> g_page_viewport_height{720};
std::atomic<double> g_page_viewport_dpr{1.0};
std::atomic<int> g_viewport_target_width{0};
std::atomic<int> g_viewport_target_height{0};
std::atomic<int> g_viewport_matched_width{0};
std::atomic<int> g_viewport_matched_height{0};
std::atomic<bool> g_viewport_match_in_flight{false};
std::atomic<std::uint64_t> g_viewport_generation{1};
std::atomic<bool> g_screencast_started{false};
// Capture startup can involve WinRT/D3D11 initialization. Keep it on the CDP
// worker rather than blocking the UI thread when the Browser panel is shown.
std::atomic<bool> g_capture_requested{false};
std::atomic<bool> g_capture_start_attempted{false};
std::atomic<bool> g_socket_ended{false};
std::atomic<int> g_capture_max_width{1280};
std::atomic<int> g_capture_max_height{720};
std::uint64_t g_next_id = 1;
std::string g_session_id;
std::string g_target_id;
std::unordered_set<std::string> g_page_targets_seen_before_primary;
std::string g_main_frame_origin;
std::unordered_map<std::string, std::string> g_frame_origins;
std::unordered_set<std::string> g_fullscreen_permission_pairs;
std::mutex g_fullscreen_context_mutex;
std::unordered_map<int, bool> g_fullscreen_context_states;
constexpr const char* kFullscreenBindingName = "__triPlayerFullscreenChanged";
constexpr const char* kFullscreenMonitorScript = R"JS(
(() => {
    const report = () => {
        const active = !!(document.fullscreenElement || document.webkitFullscreenElement);
        try {
            if (typeof window.__triPlayerFullscreenChanged === "function") {
                window.__triPlayerFullscreenChanged(active ? "1" : "0");
            }
        } catch (_) {}
    };
    const marker = "__triPlayerFullscreenMonitorInstalled";
    if (!window[marker]) {
        try { Object.defineProperty(window, marker, { value: true }); }
        catch (_) { window[marker] = true; }
        document.addEventListener("fullscreenchange", report, true);
        document.addEventListener("webkitfullscreenchange", report, true);
        window.addEventListener("pageshow", report, true);
        window.addEventListener("pagehide", () => {
            try { window.__triPlayerFullscreenChanged("0"); } catch (_) {}
        }, true);
    }
    report();
})();
)JS";

void set_status(const char* status)
{
    browser_view_set_connection_status(status ? status : "");
}

bool http_get_local(int port, const wchar_t* path, std::string& body)
{
    HINTERNET session = WinHttpOpen(L"Tri_Player/Phase2",
                                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
    {
        return false;
    }
    WinHttpSetTimeouts(session, 500, 500, 1000, 1000);

    HINTERNET connection = WinHttpConnect(session, L"127.0.0.1",
                                          static_cast<INTERNET_PORT>(port), 0);
    if (!connection)
    {
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(connection, L"GET", path,
                                           nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           0);
    if (!request)
    {
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    bool success = false;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr))
    {
        DWORD status_code = 0;
        DWORD status_size = sizeof(status_code);
        if (WinHttpQueryHeaders(request,
                                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX,
                                &status_code, &status_size,
                                WINHTTP_NO_HEADER_INDEX) && status_code == 200)
        {
            success = true;
            for (;;)
            {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request, &available))
                {
                    success = false;
                    break;
                }
                if (available == 0)
                {
                    break;
                }

                const size_t old_size = body.size();
                body.resize(old_size + available);
                DWORD read = 0;
                if (!WinHttpReadData(request, body.data() + old_size, available, &read))
                {
                    body.resize(old_size);
                    success = false;
                    break;
                }
                body.resize(old_size + read);
                if (read == 0)
                {
                    break;
                }
            }
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return success;
}

bool read_debugging_port(const std::wstring& profile_directory, int& port)
{
    const std::filesystem::path active_port_file =
        std::filesystem::path(profile_directory) / L"DevToolsActivePort";
    std::ifstream file(active_port_file);
    if (!file)
    {
        return false;
    }

    std::string first_line;
    if (!std::getline(file, first_line) || first_line.empty())
    {
        return false;
    }

    try
    {
        const int parsed_port = std::stoi(first_line);
        if (parsed_port <= 0 || parsed_port > 65535)
        {
            return false;
        }
        port = parsed_port;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::string normalize_loopback_websocket_url(std::string url)
{
    const std::string localhost_prefix = "ws://localhost:";
    const size_t localhost_position = url.find(localhost_prefix);
    if (localhost_position != std::string::npos)
    {
        url.replace(localhost_position, localhost_prefix.size(), "ws://127.0.0.1:");
    }
    const std::string ipv6_prefix = "ws://[::1]:";
    const size_t ipv6_position = url.find(ipv6_prefix);
    if (ipv6_position != std::string::npos)
    {
        url.replace(ipv6_position, ipv6_prefix.size(), "ws://127.0.0.1:");
    }
    return url;
}

bool wait_for_devtools_endpoint(const std::wstring& profile_directory,
                                std::string& websocket_url,
                                std::string& websocket_origin,
                                std::string& error)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int port = 0;
    std::string last_http_error;

    while (!g_stop.load() && std::chrono::steady_clock::now() < deadline)
    {
        if (!chrome_launcher_is_running())
        {
            error = "Chrome exited before its DevTools endpoint became available.";
            return false;
        }

        if (read_debugging_port(profile_directory, port))
        {
            std::string response;
            if (http_get_local(port, L"/json/version", response))
            {
                try
                {
                    const Json version = Json::parse(response);
                    const std::string value = version.value("webSocketDebuggerUrl", "");
                    if (!value.empty())
                    {
                        websocket_url = normalize_loopback_websocket_url(value);
                        websocket_origin = "http://127.0.0.1:" + std::to_string(port);
                        return true;
                    }
                }
                catch (const std::exception& exception)
                {
                    last_http_error = exception.what();
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (!g_stop.load())
    {
        error = last_http_error.empty()
            ? "Timed out waiting for Chrome's DevTools endpoint. Check that the dedicated profile is not already open."
            : "Chrome's DevTools endpoint returned invalid data: " + last_http_error;
    }
    return false;
}

std::uint64_t queue_command(const std::string& method,
                            const Json& params,
                            const std::string& session_id,
                            ResponseCallback callback = {})
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running.load() || g_stop.load())
    {
        return 0;
    }

    const std::uint64_t id = g_next_id++;
    OutboundCommand command;
    command.id = id;
    command.method = method;
    command.params = params;
    command.session_id = session_id;
    g_outgoing.push(std::move(command));
    if (callback)
    {
        g_response_callbacks.emplace(id, std::move(callback));
    }
    g_wake.notify_one();
    return id;
}

void close_secondary_page_target(const std::string& target_id)
{
    if (target_id.empty())
    {
        return;
    }

    std::string primary_target;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        primary_target = g_target_id;
        if (primary_target.empty())
        {
            g_page_targets_seen_before_primary.insert(target_id);
            return;
        }
    }

    if (target_id != primary_target)
    {
        // Keep the dedicated browser to exactly one managed page target. This
        // catches middle-clicks, Ctrl-clicks, target=_blank links and popups.
        queue_command("Target.closeTarget", Json{{"targetId", target_id}}, {});
        app_log("cdp", "Closed secondary Chrome page target %s", target_id.c_str());
    }
}

void invalidate_viewport_match_state(void)
{
    // Cancel any outstanding asynchronous probe chain. A response from the old
    // fullscreen state must never mark a newer window size as already matched.
    g_viewport_generation.fetch_add(1);
    g_viewport_target_width.store(0);
    g_viewport_target_height.store(0);
    g_viewport_matched_width.store(0);
    g_viewport_matched_height.store(0);
    g_viewport_match_in_flight.store(false);
}

void queue_page_viewport_metrics_refresh(void);

void apply_fullscreen_context_state(bool fullscreen)
{
    const bool was_fullscreen = browser_view_is_page_fullscreen();
    if (was_fullscreen == fullscreen)
    {
        return;
    }

    // The Chrome page viewport changes when an HTML video enters/exits
    // fullscreen. Invalidate the former panel match immediately so the normal
    // Browser draw path must re-measure and resize Chrome on the next layout.
    invalidate_viewport_match_state();
    browser_view_set_page_fullscreen(fullscreen);
    queue_page_viewport_metrics_refresh();
}

void publish_fullscreen_context_state(void)
{
    bool any_frame_fullscreen = false;
    {
        std::lock_guard<std::mutex> lock(g_fullscreen_context_mutex);
        for (const auto& entry : g_fullscreen_context_states)
        {
            if (entry.second)
            {
                any_frame_fullscreen = true;
                break;
            }
        }
    }
    apply_fullscreen_context_state(any_frame_fullscreen);
}

void reset_fullscreen_context_states(void)
{
    {
        std::lock_guard<std::mutex> lock(g_fullscreen_context_mutex);
        g_fullscreen_context_states.clear();
    }
    apply_fullscreen_context_state(false);
}

void install_fullscreen_monitor_in_frame(const std::string& session_id,
                                         const Json& frame_tree_node)
{
    const Json frame = frame_tree_node.value("frame", Json::object());
    const std::string frame_id = frame.value("id", "");
    if (!frame_id.empty())
    {
        queue_command("Page.createIsolatedWorld",
                      Json{{"frameId", frame_id}, {"worldName", "TriPlayerFullscreenMonitor"}},
                      session_id,
            [session_id](const Json& world_response)
            {
                if (world_response.contains("error"))
                {
                    return; // A frame may detach while the frame tree is being walked.
                }
                const int context_id = world_response.value("result", Json::object())
                                                   .value("executionContextId", 0);
                if (context_id <= 0)
                {
                    return;
                }
                queue_command("Runtime.evaluate",
                    Json{{"expression", kFullscreenMonitorScript},
                         {"contextId", context_id}, {"returnByValue", true}},
                    session_id);
            });
    }

    const Json children = frame_tree_node.value("childFrames", Json::array());
    if (children.is_array())
    {
        for (const Json& child : children)
        {
            if (child.is_object())
            {
                install_fullscreen_monitor_in_frame(session_id, child);
            }
        }
    }
}

void install_page_fullscreen_monitor(const std::string& session_id)
{
    // Queue the setup commands together and in protocol order. This guarantees
    // the new-document listener is registered before the user can navigate from
    // the Browser toolbar immediately after the page attaches.
    queue_command("Runtime.enable", Json::object(), session_id,
        [](const Json& response)
        {
            if (response.contains("error"))
            {
                app_log("cdp", "Could not enable Runtime for fullscreen monitoring");
            }
        });

    queue_command("Runtime.addBinding", Json{{"name", kFullscreenBindingName}}, session_id,
        [](const Json& response)
        {
            if (response.contains("error"))
            {
                app_log("cdp", "Could not install the fullscreen state binding");
            }
        });

    queue_command("Page.addScriptToEvaluateOnNewDocument",
                  Json{{"source", kFullscreenMonitorScript}}, session_id,
        [](const Json& response)
        {
            if (response.contains("error"))
            {
                app_log("cdp", "Could not install fullscreen listener for new documents");
            }
        });

    queue_command("Page.getFrameTree", Json::object(), session_id,
        [session_id](const Json& tree_response)
        {
            if (tree_response.contains("error"))
            {
                return;
            }
            const Json tree = tree_response.value("result", Json::object())
                                          .value("frameTree", Json::object());
            install_fullscreen_monitor_in_frame(session_id, tree);
        });
}

// FapTap connects to Tri_Player's Buttplug endpoint at ws://localhost:12345.
// Chrome gates public-site access to loopback services behind the Local Network
// Access permission. Pre-grant only the loopback permission for the exact origin
// observed in the user's HAR; do not use Browser.grantPermissions (which resets
// every other permission) or a wildcard Chrome command-line exception.
constexpr const char* kFapTapOrigin = "https://faptap.net";

std::string serialized_origin_from_url(const std::string& url)
{
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos)
    {
        return {};
    }

    std::string scheme = url.substr(0, scheme_end);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme != "http" && scheme != "https")
    {
        return {};
    }

    const size_t authority_begin = scheme_end + 3;
    const size_t authority_end = url.find_first_of("/?#", authority_begin);
    std::string authority = url.substr(authority_begin,
        authority_end == std::string::npos ? std::string::npos : authority_end - authority_begin);
    const size_t credentials_end = authority.rfind('@');
    if (credentials_end != std::string::npos)
    {
        authority.erase(0, credentials_end + 1);
    }
    if (authority.empty() || authority.find_first_of(" \t\r\n") != std::string::npos)
    {
        return {};
    }

    std::transform(authority.begin(), authority.end(), authority.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    // Serialized origins omit their scheme's default port.
    if (scheme == "http" && authority.size() > 3 && authority.compare(authority.size() - 3, 3, ":80") == 0)
    {
        authority.resize(authority.size() - 3);
    }
    else if (scheme == "https" && authority.size() > 4 && authority.compare(authority.size() - 4, 4, ":443") == 0)
    {
        authority.resize(authority.size() - 4);
    }

    return scheme + "://" + authority;
}

void queue_fullscreen_permission(const std::string& embedding_origin,
                                 const std::string& embedded_origin = {})
{
    if (embedding_origin.empty())
    {
        return;
    }

    const std::string key = embedding_origin + "\n" + embedded_origin;
    if (!g_fullscreen_permission_pairs.insert(key).second)
    {
        return;
    }

    Json params = {
        {"permission", Json{{"name", "fullscreen"}, {"allowWithoutGesture", true}}},
        {"setting", "granted"},
        {"origin", embedding_origin}
    };
    if (!embedded_origin.empty() && embedded_origin != embedding_origin)
    {
        params["embeddedOrigin"] = embedded_origin;
    }

    if (queue_command("Browser.setPermission", params, {},
        [embedding_origin, embedded_origin](const Json& response)
        {
            if (response.contains("error"))
            {
                app_log("cdp", "Could not pre-authorize fullscreen for %s%s%s",
                        embedding_origin.c_str(),
                        embedded_origin.empty() ? "" : " embedding ",
                        embedded_origin.c_str());
                return;
            }
            app_log("cdp", "Fullscreen permission (allowWithoutGesture) granted for %s%s%s",
                    embedding_origin.c_str(),
                    embedded_origin.empty() ? "" : " embedding ",
                    embedded_origin.c_str());
        }) == 0)
    {
        g_fullscreen_permission_pairs.erase(key);
    }
}

void queue_faptap_loopback_permission()
{
    const Json permission_params = {
        {"permission", Json{{"name", "loopback-network"}}},
        {"setting", "granted"},
        {"origin", kFapTapOrigin}
    };

    if (queue_command("Browser.setPermission", permission_params, {},
        [](const Json& response)
        {
            if (!response.contains("error"))
            {
                app_log("cdp", "Pre-granted loopback-network for %s", kFapTapOrigin);
                return;
            }

            // Chrome builds that shipped the original, combined LNA permission
            // before the local/loopback split used this descriptor. It remains
            // origin-scoped to FapTap; modern Chrome takes the narrower branch above.
            const Json legacy_params = {
                {"permission", Json{{"name", "local-network-access"}}},
                {"setting", "granted"},
                {"origin", kFapTapOrigin}
            };
            if (queue_command("Browser.setPermission", legacy_params, {},
                [](const Json& legacy_response)
                {
                    if (!legacy_response.contains("error"))
                    {
                        app_log("cdp", "Pre-granted legacy local-network-access for %s", kFapTapOrigin);
                    }
                    else
                    {
                        app_log("cdp", "Chrome does not expose a CDP loopback permission override; FapTap may show its normal one-time permission prompt");
                    }
                }) == 0)
            {
                app_log("cdp", "Could not queue the legacy FapTap loopback permission override");
            }
        }) == 0)
    {
        app_log("cdp", "Could not queue the FapTap loopback permission override");
    }
}

std::string current_session_id()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_session_id;
}

void queue_page_viewport_metrics_refresh(void)
{
    if (!g_page_ready.load())
    {
        return;
    }

    const std::string session = current_session_id();
    if (session.empty())
    {
        return;
    }

    // Read the top-level page viewport after fullscreen layout has settled.
    // CDP mouse coordinates are CSS pixels relative to this viewport, so using
    // the pre-fullscreen dimensions makes video-control clicks land elsewhere.
    const std::string expression =
        "new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(() => "
        "resolve({width:window.innerWidth,height:window.innerHeight,dpr:window.devicePixelRatio}))))";
    const Json params = {
        {"expression", expression},
        {"awaitPromise", true},
        {"returnByValue", true}
    };

    queue_command("Runtime.evaluate", params, session,
        [session](const Json& response)
        {
            if (response.contains("error") || session != current_session_id())
            {
                return;
            }

            const Json remote_result = response.value("result", Json::object())
                                              .value("result", Json::object());
            const Json value = remote_result.value("value", Json::object());
            if (!value.is_object())
            {
                return;
            }

            const int width = value.value("width", 0);
            const int height = value.value("height", 0);
            const double dpr = value.value("dpr", 1.0);
            if (width > 0 && height > 0 && std::isfinite(dpr) && dpr > 0.1 && dpr <= 8.0)
            {
                g_page_viewport_width.store(width);
                g_page_viewport_height.store(height);
                g_page_viewport_dpr.store(dpr);
                browser_capture_set_page_viewport(width, height, dpr);
                app_log("cdp", "Page viewport refreshed: %d x %d CSS px, DPR %.3f",
                        width, height, dpr);
            }
        });
}

void queue_start_screencast(const std::string& session)
{
    if (session.empty() || !g_capture_requested.load())
    {
        return;
    }

    // WGC is started on the CDP worker after Chrome's primary page is attached,
    // so its HWND and web viewport are available. If WGC cannot initialize,
    // browser_capture_start automatically starts the JPEG/WIC fallback.
    if (!browser_capture_stream_is_running())
    {
        // Visibility can change while WGC is initializing. Check before and
        // after startup so a just-hidden Browser cannot leave capture running.
        if (!g_capture_requested.load())
        {
            return;
        }
        if (!browser_capture_start(chrome_launcher_get_main_window_handle()))
        {
            set_status("Chrome is connected, but neither WGC nor the JPEG capture fallback could start.");
            app_log("cdp", "Could not start either browser capture backend");
            return;
        }
        if (!g_capture_requested.load())
        {
            browser_capture_request_stop_stream();
            return;
        }
    }

    if (browser_capture_is_using_wgc())
    {
        // No Page.startScreencast request is made in WGC mode. The page is
        // captured directly from the Chrome HWND, with only the page viewport
        // cropped from the D3D11 frame.
        g_screencast_started.store(false);
        set_status("Chrome connected. Windows Graphics Capture is active.");
        return;
    }

    bool expected = false;
    if (!g_screencast_started.compare_exchange_strong(expected, true))
    {
        return;
    }

    constexpr int kScreencastJpegQuality = 95;
    const Json params = {
        {"format", "jpeg"},
        {"quality", kScreencastJpegQuality},
        {"maxWidth", g_capture_max_width.load()},
        {"maxHeight", g_capture_max_height.load()},
        {"everyNthFrame", 1}
    };

    if (queue_command("Page.startScreencast", params, session,
        [](const Json& response)
        {
            if (response.contains("error"))
            {
                g_screencast_started.store(false);
                set_status("Chrome is connected, but Page.startScreencast failed.");
                app_log("cdp", "Page.startScreencast returned an error");
            }
            else if (g_screencast_started.load())
            {
                set_status("Chrome connected. Live page capture is active (JPEG fallback).");
                app_log("cdp", "Chrome page screencast started as fallback");
            }
        }) == 0)
    {
        g_screencast_started.store(false);
    }
}

void handle_response_or_event(const Json& message)
{
    if (message.contains("id") &&
        (message["id"].is_number_unsigned() || message["id"].is_number_integer()))
    {
        const std::uint64_t id = message["id"].get<std::uint64_t>();
        ResponseCallback callback;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_response_callbacks.find(id);
            if (it != g_response_callbacks.end())
            {
                callback = std::move(it->second);
                g_response_callbacks.erase(it);
            }
        }
        if (callback)
        {
            callback(message);
        }
        return;
    }

    if (!message.contains("method") || !message["method"].is_string())
    {
        return;
    }

    const std::string method = message["method"].get<std::string>();
    if (method == "Target.targetCreated")
    {
        const Json params = message.value("params", Json::object());
        const Json info = params.value("targetInfo", Json::object());
        if (info.value("type", std::string{}) == "page")
        {
            close_secondary_page_target(info.value("targetId", std::string{}));
        }
    }
    else if (method == "Target.targetDestroyed")
    {
        const std::string destroyed_id = message.value("params", Json::object())
                                                  .value("targetId", std::string{});
        if (!destroyed_id.empty())
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_page_targets_seen_before_primary.erase(destroyed_id);
        }
    }
    else if (method == "Runtime.bindingCalled")
    {
        const Json params = message.value("params", Json::object());
        if (params.value("name", std::string{}) == kFullscreenBindingName)
        {
            const int context_id = params.value("executionContextId", 0);
            const std::string payload = params.value("payload", "0");
            if (context_id > 0)
            {
                {
                    std::lock_guard<std::mutex> lock(g_fullscreen_context_mutex);
                    g_fullscreen_context_states[context_id] = (payload == "1");
                }
                publish_fullscreen_context_state();
            }
        }
    }
    else if (method == "Runtime.executionContextDestroyed")
    {
        const int context_id = message.value("params", Json::object())
                                      .value("executionContextId", 0);
        if (context_id > 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_fullscreen_context_mutex);
                g_fullscreen_context_states.erase(context_id);
            }
            publish_fullscreen_context_state();
        }
    }
    else if (method == "Runtime.executionContextsCleared")
    {
        reset_fullscreen_context_states();
    }
    else if (method == "Page.frameNavigated")
    {
        const Json frame = message.value("params", Json::object()).value("frame", Json::object());
        if (frame.contains("id") && frame["id"].is_string() &&
            frame.contains("url") && frame["url"].is_string())
        {
            const std::string frame_id = frame["id"].get<std::string>();
            const std::string frame_url = frame["url"].get<std::string>();
            const std::string frame_origin = serialized_origin_from_url(frame_url);
            const bool is_main_frame = !frame.contains("parentId");

            if (is_main_frame)
            {
                reset_fullscreen_context_states();
                browser_view_set_current_url(frame_url.c_str());
                browser_view_set_current_title("");
                g_loading.store(true);
                g_main_frame_origin = frame_origin;
                g_frame_origins.clear();
                g_frame_origins[frame_id] = frame_origin;
                // Fullscreen requests normally need a short-lived user gesture.
                // The Browser panel forwards clicks over CDP, but Chrome can
                // discard that activation when the real Chrome window is not
                // foreground. Grant the CDP fullscreen permission only to the
                // exact origin currently loaded in the main frame.
                queue_fullscreen_permission(frame_origin);
            }
            else
            {
                const std::string parent_id = frame.value("parentId", "");
                const auto parent = g_frame_origins.find(parent_id);
                const std::string parent_origin = parent != g_frame_origins.end()
                    ? parent->second : g_main_frame_origin;
                g_frame_origins[frame_id] = frame_origin;
                // Also cover cross-origin embedded video players. This remains
                // scoped to the exact top/embedded origin pair and does not
                // loosen fullscreen for unrelated sites or frames.
                if (!parent_origin.empty() && !frame_origin.empty())
                {
                    queue_fullscreen_permission(parent_origin, frame_origin);
                }
            }
        }
    }
    else if (method == "Page.frameResized")
    {
        // Native Chrome window changes (including moving between monitors) can
        // update the page viewport without a DOM fullscreenchange event.
        queue_page_viewport_metrics_refresh();
    }
    else if (method == "Page.frameStartedLoading")
    {
        g_loading.store(true);
    }
    else if (method == "Page.loadEventFired")
    {
        g_loading.store(false);
        const std::string session = current_session_id();
        if (!session.empty())
        {
            queue_command("Runtime.evaluate",
                          Json{{"expression", "document.title"}, {"returnByValue", true}},
                          session,
                [](const Json& title_response)
                {
                    if (title_response.contains("error"))
                    {
                        return;
                    }
                    const Json result = title_response.value("result", Json::object())
                                                    .value("result", Json::object());
                    const Json value = result.value("value", Json());
                    if (value.is_string())
                    {
                        const std::string title = value.get<std::string>();
                        browser_view_set_current_title(title.c_str());
                    }
                });
        }
    }
    else if (method == "Page.screencastFrame")
    {
        const Json params = message.value("params", Json::object());
        const std::string encoded_frame = params.value("data", "");
        const int frame_session_id = params.value("sessionId", 0);

        if (!encoded_frame.empty() && !browser_capture_is_using_wgc())
        {
            browser_capture_submit_jpeg_base64(encoded_frame);
        }

        // Acknowledge promptly; decoding runs independently and the capture
        // module keeps only its newest compressed/decoded frame.
        if (frame_session_id > 0)
        {
            queue_command("Page.screencastFrameAck",
                          Json{{"sessionId", frame_session_id}}, current_session_id());
        }
    }
    else if (method == "Target.targetCrashed")
    {
        reset_fullscreen_context_states();
        g_page_ready.store(false);
        g_screencast_started.store(false);
        g_capture_start_attempted.store(false);
        g_socket_ended.store(true);
        set_status("The Chrome page crashed. Reconnect from the Browser panel to attach again.");
    }
}

bool queue_viewport_match_probe(int physical_width, int physical_height, int attempt,
                                std::uint64_t generation)
{
    if (generation != g_viewport_generation.load() ||
        !g_page_ready.load() || physical_width <= 0 || physical_height <= 0)
    {
        return false;
    }

    const std::string session = current_session_id();
    if (session.empty())
    {
        return false;
    }

    // Wait for the window manager and Chrome compositor to settle before
    // measuring. This is important when the Browser panel changes size because
    // Tri_Player entered/exited fullscreen or a video changed its layout.
    const std::string expression =
        "new Promise(resolve => setTimeout(() => requestAnimationFrame(() => requestAnimationFrame(() => "
        "resolve({width:window.innerWidth,height:window.innerHeight,dpr:window.devicePixelRatio}))), 140))";
    const Json params = {
        {"expression", expression},
        {"awaitPromise", true},
        {"returnByValue", true}
    };

    return queue_command("Runtime.evaluate", params, session,
        [physical_width, physical_height, attempt, generation](const Json& response)
        {
            // A fullscreen transition invalidates this chain. Do not let an old
            // callback clear the in-flight flag belonging to the new size.
            if (generation != g_viewport_generation.load())
            {
                return;
            }

            if (g_viewport_target_width.load() != physical_width ||
                g_viewport_target_height.load() != physical_height)
            {
                g_viewport_match_in_flight.store(false);
                return;
            }

            const auto finish_probe = [generation]
            {
                if (generation == g_viewport_generation.load())
                {
                    g_viewport_match_in_flight.store(false);
                }
            };

            if (response.contains("error"))
            {
                app_log("cdp", "Could not measure Chrome's page viewport for panel resize");
                finish_probe();
                return;
            }

            const Json remote_result = response.value("result", Json::object())
                                              .value("result", Json::object());
            const Json value = remote_result.value("value", Json::object());
            if (!value.is_object())
            {
                finish_probe();
                return;
            }

            const int current_css_width = value.value("width", 0);
            const int current_css_height = value.value("height", 0);
            const double device_scale_factor = value.value("dpr", 1.0);
            if (current_css_width <= 0 || current_css_height <= 0 ||
                !std::isfinite(device_scale_factor) || device_scale_factor <= 0.1 ||
                device_scale_factor > 8.0)
            {
                finish_probe();
                return;
            }

            g_page_viewport_width.store(current_css_width);
            g_page_viewport_height.store(current_css_height);
            g_page_viewport_dpr.store(device_scale_factor);

            const int target_css_width = std::max(1, static_cast<int>(std::lround(
                static_cast<double>(physical_width) / device_scale_factor)));
            const int target_css_height = std::max(1, static_cast<int>(std::lround(
                static_cast<double>(physical_height) / device_scale_factor)));

            const int width_delta = target_css_width - current_css_width;
            const int height_delta = target_css_height - current_css_height;
            if (std::abs(width_delta) <= 2 && std::abs(height_delta) <= 2)
            {
                g_viewport_matched_width.store(physical_width);
                g_viewport_matched_height.store(physical_height);
                finish_probe();
                app_log("cdp", "Chrome page viewport now matches Browser panel (%d x %d px)",
                        physical_width, physical_height);
                return;
            }

            g_viewport_matched_width.store(0);
            g_viewport_matched_height.store(0);
            if (attempt >= 5)
            {
                app_log("cdp", "Chrome viewport resize has not converged (%d x %d vs %d x %d CSS px); will retry",
                        current_css_width, current_css_height,
                        target_css_width, target_css_height);
                finish_probe();
                return;
            }

            if (!chrome_launcher_resize_for_page_viewport(
                    target_css_width, target_css_height,
                    current_css_width, current_css_height,
                    device_scale_factor))
            {
                app_log("cdp", "Could not resize Chrome's native window to match the Browser panel; will retry");
                finish_probe();
                return;
            }

            // Keep the in-flight flag set across the bounded correction chain.
            // The next probe waits for a fresh pair of compositor frames.
            if (!queue_viewport_match_probe(physical_width, physical_height, attempt + 1, generation))
            {
                finish_probe();
            }
        }) != 0;
}

void attach_to_first_page()
{
    queue_command("Target.getTargets", Json::object(), {},
        [](const Json& response)
        {
            if (response.contains("error"))
            {
                set_status("Chrome connected, but target discovery failed.");
                g_socket_ended.store(true);
                return;
            }

            const Json targets = response.value("result", Json::object())
                                         .value("targetInfos", Json::array());
            std::string target_id;
            std::unordered_set<std::string> page_target_ids;
            for (const Json& target : targets)
            {
                if (target.is_object() && target.value("type", std::string{}) == "page" &&
                    target.contains("targetId") && target["targetId"].is_string())
                {
                    const std::string id = target["targetId"].get<std::string>();
                    page_target_ids.insert(id);
                    if (target_id.empty())
                    {
                        target_id = id;
                    }
                }
            }

            if (target_id.empty())
            {
                set_status("Chrome is running, but no page target was found.");
                g_socket_ended.store(true);
                return;
            }

            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_target_id = target_id;
                for (const std::string& id : g_page_targets_seen_before_primary)
                {
                    if (id != target_id)
                    {
                        page_target_ids.insert(id);
                    }
                }
                g_page_targets_seen_before_primary.clear();
            }

            for (const std::string& id : page_target_ids)
            {
                if (id != target_id)
                {
                    queue_command("Target.closeTarget", Json{{"targetId", id}}, {});
                    app_log("cdp", "Closed extra page target discovered at startup: %s", id.c_str());
                }
            }

            queue_command("Target.attachToTarget",
                          Json{{"targetId", target_id}, {"flatten", true}},
                          {},
                [](const Json& attach_response)
                {
                    if (attach_response.contains("error"))
                    {
                        set_status("Chrome connected, but Tri_Player could not attach to its page.");
                        g_socket_ended.store(true);
                        return;
                    }

                    const std::string session_id = attach_response.value("result", Json::object())
                                                                  .value("sessionId", "");
                    if (session_id.empty())
                    {
                        set_status("Chrome returned an invalid DevTools page session.");
                        g_socket_ended.store(true);
                        return;
                    }

                    {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_session_id = session_id;
                    }

                    // Always start from Chrome's real native page viewport. Panel-size
                    // matching is handled separately by resizing the native window after
                    // measuring window.innerWidth/innerHeight; never emulate a larger
                    // viewport than Chrome can physically display (the earlier approach
                    // caused the upper-left-quadrant crop).
                    queue_command("Emulation.clearDeviceMetricsOverride", Json::object(), session_id);

                    queue_command("Page.enable", Json::object(), session_id,
                        [session_id](const Json& page_response)
                        {
                            if (page_response.contains("error"))
                            {
                                set_status("Chrome is attached, but the Page domain could not be enabled.");
                                g_socket_ended.store(true);
                                return;
                            }
                            g_loading.store(false);
                            g_capture_start_attempted.store(false);
                            reset_fullscreen_context_states();
                            install_page_fullscreen_monitor(session_id);
                            // Enable toolbar navigation only after the fullscreen
                            // listener commands are ahead of user navigation in
                            // the CDP outbound queue.
                            g_page_ready.store(true);
                            queue_page_viewport_metrics_refresh();
                            queue_command("Page.getLayoutMetrics", Json::object(), session_id,
                                [](const Json& metrics_response)
                                {
                                    if (metrics_response.contains("error"))
                                    {
                                        return;
                                    }
                                    const Json result = metrics_response.value("result", Json::object());
                                    Json layout = result.value("cssLayoutViewport", Json::object());
                                    int width = layout.value("clientWidth", 0);
                                    int height = layout.value("clientHeight", 0);
                                    if (width <= 0 || height <= 0)
                                    {
                                        const Json visual = result.value("cssVisualViewport", Json::object());
                                        width = visual.value("clientWidth", width);
                                        height = visual.value("clientHeight", height);
                                    }
                                    if (width > 0 && height > 0)
                                    {
                                        g_page_viewport_width.store(width);
                                        g_page_viewport_height.store(height);
                                        browser_capture_set_page_viewport(width, height,
                                                                          g_page_viewport_dpr.load());
                                        app_log("cdp", "Chrome page viewport: %d x %d", width, height);
                                    }
                                });
                            cdp_client_set_capture_size(g_capture_max_width.load(),
                                                        g_capture_max_height.load());
                            set_status("Connected to Chrome. Waiting for the Browser panel to request live page capture...");
                            if (browser_view_is_open())
                            {
                                cdp_client_set_screencast_active(true);
                            }
                            app_log("cdp", "Attached to Chrome page and enabled Page domain");
                            // Chrome opens as a normal, visible window so its
                            // compositor and CDP input remain active. Once startup
                            // is complete, return foreground focus to Tri_Player.
                            chrome_launcher_return_to_app();
                        });

                    queue_command("Page.getFrameTree", Json::object(), session_id,
                        [](const Json& tree_response)
                        {
                            if (tree_response.contains("error"))
                            {
                                return;
                            }
                            const Json frame = tree_response.value("result", Json::object())
                                                              .value("frameTree", Json::object())
                                                              .value("frame", Json::object());
                            if (frame.contains("url") && frame["url"].is_string())
                            {
                                browser_view_set_current_url(frame["url"].get<std::string>().c_str());
                            }
                        });
                });
        });
}

void worker_main(std::wstring profile_directory)
{
    set_status("Waiting for Chrome's DevTools endpoint...");
    std::string websocket_url;
    std::string websocket_origin;
    std::string discovery_error;
    if (!wait_for_devtools_endpoint(profile_directory, websocket_url,
                                    websocket_origin, discovery_error))
    {
        if (!g_stop.load())
        {
            set_status(discovery_error.c_str());
            app_log("cdp", "%s", discovery_error.c_str());
        }
        g_running.store(false);
        return;
    }

    app_log("cdp", "Connecting to Chrome DevTools over loopback");
    g_main_frame_origin.clear();
    g_frame_origins.clear();
    g_fullscreen_permission_pairs.clear();
    reset_fullscreen_context_states();

    ix::WebSocket websocket;
    websocket.setUrl(websocket_url);

    // IXWebSocket 12.1.0 supplies an Origin header by default using the
    // "ws://host:port" URL. Chrome's DevTools endpoint rejects that origin
    // with HTTP 403. Chrome accepts the matching loopback HTTP origin,
    // including the dynamically assigned debugging port. Keep it exact
    // rather than weakening the CDP guard with --remote-allow-origins=*.
    ix::WebSocketHttpHeaders handshake_headers;
    handshake_headers.emplace("Origin", websocket_origin);
    websocket.setExtraHeaders(handshake_headers);

    websocket.setHandshakeTimeout(5);
    websocket.disableAutomaticReconnection();
    websocket.disablePerMessageDeflate();
    websocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& message)
    {
        if (!message)
        {
            return;
        }

        if (message->type == ix::WebSocketMessageType::Open)
        {
            g_connected.store(true);
            set_status("Chrome connected. Attaching to its page...");
            app_log("cdp", "DevTools WebSocket connected");
            // Queue this browser-context permission override before the page is
            // attached/navigated, so FapTap never has to surface Chrome's modal
            // loopback-access prompt. The grant is limited to https://faptap.net.
            queue_faptap_loopback_permission();
            // Discover page targets before selecting the primary tab. Startup
            // targets are collected and all but the selected capture page are
            // closed; any page created afterward is closed immediately by the
            // Target.targetCreated handler.
            queue_command("Target.setDiscoverTargets", Json{{"discover", true}}, {});
            attach_to_first_page();
        }
        else if (message->type == ix::WebSocketMessageType::Message && !message->binary)
        {
            try
            {
                handle_response_or_event(Json::parse(message->str));
            }
            catch (const std::exception& exception)
            {
                app_log("cdp", "Ignored malformed CDP message: %s", exception.what());
            }
        }
        else if (message->type == ix::WebSocketMessageType::Error)
        {
            reset_fullscreen_context_states();
            g_screencast_started.store(false);
            g_socket_ended.store(true);
            if (!g_stop.load())
            {
                const std::string text = "Chrome DevTools connection error: " + message->errorInfo.reason;
                set_status(text.c_str());
                app_log("cdp", "%s", text.c_str());
            }
        }
        else if (message->type == ix::WebSocketMessageType::Close)
        {
            reset_fullscreen_context_states();
            g_screencast_started.store(false);
            g_socket_ended.store(true);
            g_connected.store(false);
            g_page_ready.store(false);
            if (!g_stop.load())
            {
                set_status("Chrome DevTools disconnected. Reopen the Browser panel to reconnect.");
                app_log("cdp", "DevTools WebSocket closed");
            }
        }
    });

    g_socket_ended.store(false);
    websocket.start();
    const auto handshake_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    bool chrome_window_seen = false;
    bool chrome_window_closed = false;

    while (!g_stop.load())
    {
        std::queue<OutboundCommand> pending;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait_for(lock, std::chrono::milliseconds(40), []
            {
                return g_stop.load() || !g_outgoing.empty() ||
                       (g_capture_requested.load() && g_page_ready.load() &&
                        !g_capture_start_attempted.load());
            });
            if (g_connected.load())
            {
                std::swap(pending, g_outgoing);
            }
        }

        while (!pending.empty())
        {
            const OutboundCommand command = std::move(pending.front());
            pending.pop();

            Json packet = {
                {"id", command.id},
                {"method", command.method},
                {"params", command.params}
            };
            if (!command.session_id.empty())
            {
                packet["sessionId"] = command.session_id;
            }
            const auto result = websocket.send(packet.dump());
            (void)result;
        }

        // WGC startup performs WinRT/D3D11 initialization and can take a few
        // hundred milliseconds. Run it on this worker, never from an ImGui or
        // OpenXR callback. A single attempt is made per visible interval.
        if (g_capture_requested.load() && g_page_ready.load() &&
            !g_capture_start_attempted.exchange(true))
        {
            queue_start_screencast(current_session_id());
        }

        // A Chrome window can be closed while background Chrome helper
        // processes remain alive. Wait until the real browser window has been
        // observed once, then treat its disappearance as the user's close action.
        // Check this before g_socket_ended because closing the last page can close
        // the CDP WebSocket in the same interval.
        if (!chrome_launcher_is_running())
        {
            chrome_window_closed = true;
            if (!g_stop.load())
            {
                browser_view_notify_chrome_closed();
            }
            break;
        }

        const bool chrome_window_exists = chrome_launcher_has_main_window();
        if (chrome_window_exists)
        {
            chrome_window_seen = true;
        }
        else if (chrome_window_seen)
        {
            chrome_window_closed = true;
            if (!g_stop.load())
            {
                browser_view_notify_chrome_closed();
            }
            break;
        }

        if (g_socket_ended.load())
        {
            break;
        }
        if (!g_connected.load() && std::chrono::steady_clock::now() >= handshake_deadline)
        {
            if (!g_stop.load())
            {
                set_status("Timed out connecting to Chrome's DevTools endpoint.");
            }
            break;
        }
    }

    websocket.stop();
    if (chrome_window_closed && !g_stop.load())
    {
        // Chrome can leave background helpers running after its last window is
        // closed by the user. In normal operation the worker can clean up that
        // orphaned session. During application shutdown, however, the main
        // thread owns process teardown and performs it after joining this worker.
        chrome_launcher_shutdown();
    }
    g_connected.store(false);
    g_page_ready.store(false);
    g_loading.store(false);
    reset_fullscreen_context_states();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::queue<OutboundCommand> empty;
        std::swap(g_outgoing, empty);
        g_response_callbacks.clear();
        g_session_id.clear();
        g_target_id.clear();
        g_page_targets_seen_before_primary.clear();
    }
    g_running.store(false);
}

} // namespace

bool cdp_client_start(const std::wstring& profile_directory)
{
    cdp_client_stop();
    if (profile_directory.empty())
    {
        set_status("The dedicated Chrome profile folder is unavailable.");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::queue<OutboundCommand> empty;
        std::swap(g_outgoing, empty);
        g_response_callbacks.clear();
        g_session_id.clear();
        g_target_id.clear();
        g_page_targets_seen_before_primary.clear();
        g_next_id = 1;
    }
    g_stop.store(false);
    g_connected.store(false);
    g_page_ready.store(false);
    g_loading.store(false);
    g_screencast_started.store(false);
    g_capture_requested.store(false);
    g_capture_start_attempted.store(false);
    g_socket_ended.store(false);
    g_running.store(true);
    g_worker = std::thread(worker_main, profile_directory);
    return true;
}

bool cdp_client_close_browser(void)
{
    // Browser.close is a browser-level command (no page session ID). It gives
    // Chrome a chance to flush its profile and close its own renderer processes
    // before chrome_launcher_shutdown applies the Job-object safety fallback.
    if (!g_connected.load() || !g_running.load() || g_stop.load())
    {
        return false;
    }
    return queue_command("Browser.close", Json::object(), {}) != 0;
}

void cdp_client_stop(void)
{
    g_stop.store(true);
    g_wake.notify_all();
    if (g_worker.joinable())
    {
        g_worker.join();
    }
    g_running.store(false);
    g_connected.store(false);
    g_page_ready.store(false);
    g_loading.store(false);
    g_screencast_started.store(false);
    g_capture_requested.store(false);
    g_capture_start_attempted.store(false);
    reset_fullscreen_context_states();
    invalidate_viewport_match_state();
    browser_capture_shutdown();
}

bool cdp_client_is_running(void)
{
    return g_running.load();
}

bool cdp_client_is_connected(void)
{
    return g_connected.load();
}

bool cdp_client_is_page_ready(void)
{
    return g_page_ready.load();
}

bool cdp_client_is_loading(void)
{
    return g_loading.load();
}

bool cdp_client_get_viewport_size(int* width, int* height)
{
    const int w = g_page_viewport_width.load();
    const int h = g_page_viewport_height.load();
    if (width) *width = w;
    if (height) *height = h;
    return w > 0 && h > 0;
}

bool cdp_client_get_viewport_metrics(int* css_width, int* css_height, double* device_pixel_ratio)
{
    const int width = g_page_viewport_width.load();
    const int height = g_page_viewport_height.load();
    const double dpr = g_page_viewport_dpr.load();
    if (css_width) *css_width = width;
    if (css_height) *css_height = height;
    if (device_pixel_ratio) *device_pixel_ratio = dpr;
    return width > 0 && height > 0 && std::isfinite(dpr) && dpr > 0.1;
}

void cdp_client_get_capture_size(int* width, int* height)
{
    if (width) *width = g_capture_max_width.load();
    if (height) *height = g_capture_max_height.load();
}

bool cdp_client_match_viewport_to_size(int physical_width, int physical_height)
{
    if (!g_page_ready.load() || physical_width <= 0 || physical_height <= 0)
    {
        return false;
    }

    physical_width = std::clamp(physical_width, 320, 4096);
    physical_height = std::clamp(physical_height, 240, 4096);
    const std::uint64_t generation = g_viewport_generation.load();

    const int old_width = g_viewport_target_width.exchange(physical_width);
    const int old_height = g_viewport_target_height.exchange(physical_height);
    if (old_width != physical_width || old_height != physical_height)
    {
        g_viewport_matched_width.store(0);
        g_viewport_matched_height.store(0);
    }

    if (g_viewport_matched_width.load() == physical_width &&
        g_viewport_matched_height.load() == physical_height)
    {
        return true;
    }

    bool expected = false;
    if (!g_viewport_match_in_flight.compare_exchange_strong(expected, true))
    {
        return true; // A probe/correction chain is already working on this target.
    }

    if (generation != g_viewport_generation.load())
    {
        g_viewport_match_in_flight.store(false);
        return false;
    }
    if (!queue_viewport_match_probe(physical_width, physical_height, 0, generation))
    {
        if (generation == g_viewport_generation.load())
        {
            g_viewport_match_in_flight.store(false);
        }
        return false;
    }
    return true;
}

bool cdp_client_is_viewport_matched(int physical_width, int physical_height)
{
    return physical_width > 0 && physical_height > 0 &&
           g_viewport_target_width.load() == physical_width &&
           g_viewport_target_height.load() == physical_height &&
           g_viewport_matched_width.load() == physical_width &&
           g_viewport_matched_height.load() == physical_height;
}

bool cdp_client_navigate(const std::string& url)
{
    if (!g_page_ready.load() || url.empty())
    {
        return false;
    }
    g_loading.store(true);
    return queue_command("Page.navigate", Json{{"url", url}}, current_session_id()) != 0;
}

bool cdp_client_go_back(void)
{
    if (!g_page_ready.load())
    {
        return false;
    }
    const std::string session = current_session_id();
    return queue_command("Page.getNavigationHistory", Json::object(), session,
        [session](const Json& response)
        {
            if (response.contains("error"))
            {
                return;
            }
            const Json result = response.value("result", Json::object());
            const int current = result.value("currentIndex", 0);
            const Json entries = result.value("entries", Json::array());
            if (current > 0 && current - 1 < static_cast<int>(entries.size()))
            {
                const int entry_id = entries[static_cast<size_t>(current - 1)].value("id", 0);
                g_loading.store(true);
                queue_command("Page.navigateToHistoryEntry", Json{{"entryId", entry_id}}, session);
            }
        }) != 0;
}

bool cdp_client_go_forward(void)
{
    if (!g_page_ready.load())
    {
        return false;
    }
    const std::string session = current_session_id();
    return queue_command("Page.getNavigationHistory", Json::object(), session,
        [session](const Json& response)
        {
            if (response.contains("error"))
            {
                return;
            }
            const Json result = response.value("result", Json::object());
            const int current = result.value("currentIndex", 0);
            const Json entries = result.value("entries", Json::array());
            if (current >= 0 && current + 1 < static_cast<int>(entries.size()))
            {
                const int entry_id = entries[static_cast<size_t>(current + 1)].value("id", 0);
                g_loading.store(true);
                queue_command("Page.navigateToHistoryEntry", Json{{"entryId", entry_id}}, session);
            }
        }) != 0;
}

bool cdp_client_reload(void)
{
    if (!g_page_ready.load())
    {
        return false;
    }
    g_loading.store(true);
    return queue_command("Page.reload", Json::object(), current_session_id()) != 0;
}

bool cdp_client_dispatch_mouse_event(const char* type, double x, double y,
                                     const char* button, int buttons,
                                     int click_count, int modifiers,
                                     double delta_x, double delta_y)
{
    if (!g_page_ready.load() || !type)
    {
        return false;
    }
    Json params = {
        {"type", type}, {"x", x}, {"y", y},
        {"button", button ? button : "none"},
        {"buttons", buttons}, {"clickCount", click_count},
        {"modifiers", modifiers}, {"pointerType", "mouse"}
    };
    if (std::string(type) == "mouseWheel")
    {
        params["deltaX"] = delta_x;
        params["deltaY"] = delta_y;
    }
    return queue_command("Input.dispatchMouseEvent", params, current_session_id()) != 0;
}

bool cdp_client_dispatch_key_event(const char* type, const char* key,
                                   const char* code, int virtual_key_code,
                                   int modifiers, bool auto_repeat)
{
    if (!g_page_ready.load() || !type || !key || !code)
    {
        return false;
    }
    Json params = {
        {"type", type}, {"key", key}, {"code", code},
        {"windowsVirtualKeyCode", virtual_key_code},
        {"nativeVirtualKeyCode", virtual_key_code},
        {"modifiers", modifiers}, {"autoRepeat", auto_repeat}
    };
    return queue_command("Input.dispatchKeyEvent", params, current_session_id()) != 0;
}

bool cdp_client_insert_text(const std::string& text)
{
    if (!g_page_ready.load() || text.empty())
    {
        return false;
    }
    return queue_command("Input.insertText", Json{{"text", text}}, current_session_id()) != 0;
}

bool cdp_client_query_focused_editable(CdpFocusedEditableCallback callback)
{
    if (!g_page_ready.load() || !callback)
    {
        return false;
    }

    // Keep the element reference and its current selection in the page. The
    // SteamVR keyboard is a separate OpenVR overlay, so the webpage may no
    // longer be the foreground OS surface while the keyboard is open.
    static const char* expression = R"JS((async () => {
        const clearPinnedSelection = () => {
            const pin = window.__triPlayerKeyboardSelectionPin;
            if (pin) {
                try { pin.el.removeEventListener('blur', pin.onBlur); } catch (_) {}
                try { window.removeEventListener('blur', pin.onWindowBlur); } catch (_) {}
                try { pin.el.removeAttribute('data-tri-player-keyboard-selection'); } catch (_) {}
            }
            window.__triPlayerKeyboardSelectionPin = null;
            window.__triPlayerKeyboardTextTarget = null;
        };
        clearPinnedSelection();

        // MouseReleased is queued immediately before this query. Yield one
        // renderer frame so native input controls have finalized their focus
        // and selection range before we snapshot it.
        await new Promise(resolve => requestAnimationFrame(() => resolve()));
        const el = document.activeElement;
        const isInput = el instanceof HTMLInputElement;
        const isTextarea = el instanceof HTMLTextAreaElement;
        if (!isInput && !isTextarea) {
            return { editable: false };
        }

        const type = isInput ? String(el.type || 'text').toLowerCase() : 'textarea';
        const unsupported = new Set([
            'hidden', 'checkbox', 'radio', 'button', 'submit', 'reset', 'file',
            'image', 'color', 'range', 'date', 'datetime-local', 'month', 'time', 'week'
        ]);
        if (el.disabled || el.readOnly || unsupported.has(type)) {
            window.__triPlayerKeyboardTextTarget = null;
            return { editable: false };
        }

        window.__triPlayerKeyboardTextTarget = el;
        const password = type === 'password';
        const value = password ? '' : String(el.value || '');
        let selectionStartUtf8 = 0;
        let selectionEndUtf8 = 0;
        let selectionStartUtf16 = 0;
        let selectionEndUtf16 = 0;
        if (!password) {
            const encoder = new TextEncoder();
            // Non-text input types may not expose a DOM selection range. In
            // that case, append at the end rather than accidentally inserting
            // at byte offset zero.
            selectionStartUtf8 = selectionEndUtf8 = encoder.encode(value).length;
            try {
                const start = el.selectionStart;
                const end = el.selectionEnd;
                if (Number.isInteger(start) && Number.isInteger(end)) {
                    selectionStartUtf16 = start;
                    selectionEndUtf16 = end;
                    selectionStartUtf8 = encoder.encode(value.slice(0, start)).length;
                    selectionEndUtf8 = encoder.encode(value.slice(0, end)).length;
                }
            } catch (_) {
                // Keep the end-of-value fallback.
            }
        }

        // Keep a drag-highlight visibly selected while the separate SteamVR
        // overlay is open. Chromium preserves selectionStart/End on blur, but
        // normally hides the visual highlight; refocus and restore the exact
        // captured range until the first text update is applied.
        if (!password && selectionEndUtf16 > selectionStartUtf16) {
            // Keep a strong, visible selection color even when the browser
            // surface temporarily loses native focus to the SteamVR overlay.
            const selectionStyleId = '__triPlayerKeyboardSelectionStyle';
            let selectionStyle = document.getElementById(selectionStyleId);
            if (!selectionStyle) {
                selectionStyle = document.createElement('style');
                selectionStyle.id = selectionStyleId;
                selectionStyle.textContent = `
                    input[data-tri-player-keyboard-selection="1"]::selection,
                    textarea[data-tri-player-keyboard-selection="1"]::selection {
                        background: rgba(42, 132, 255, 0.92) !important;
                        color: #ffffff !important;
                    }
                `;
                (document.head || document.documentElement).appendChild(selectionStyle);
            }
            el.setAttribute('data-tri-player-keyboard-selection', '1');
            const pin = { el, start: selectionStartUtf16, end: selectionEndUtf16,
                          onBlur: null, onWindowBlur: null };
            const restore = () => {
                if (window.__triPlayerKeyboardSelectionPin !== pin || !el.isConnected) return;
                try {
                    if (document.activeElement !== el) el.focus({ preventScroll: true });
                    el.setSelectionRange(pin.start, pin.end);
                } catch (_) {}
            };
            pin.onBlur = () => { setTimeout(restore, 0); };
            pin.onWindowBlur = () => { setTimeout(restore, 0); };
            window.__triPlayerKeyboardSelectionPin = pin;
            el.addEventListener('blur', pin.onBlur);
            window.addEventListener('blur', pin.onWindowBlur);
            restore();
        }
        return {
            editable: true,
            password,
            multiline: isTextarea,
            value,
            selectionStartUtf8,
            selectionEndUtf8
        };
    })())JS";

    const std::string session = current_session_id();
    if (session.empty())
    {
        return false;
    }

    return queue_command("Runtime.evaluate",
        Json{{"expression", expression}, {"returnByValue", true}, {"awaitPromise", true}}, session,
        [callback = std::move(callback), session](const Json& response)
        {
            CdpFocusedEditableField field;
            if (!response.contains("error") && session == current_session_id())
            {
                const Json remote = response.value("result", Json::object())
                                           .value("result", Json::object());
                const Json value = remote.value("value", Json::object());
                if (value.is_object())
                {
                    field.editable = value.value("editable", false);
                    field.password = value.value("password", false);
                    field.multiline = value.value("multiline", false);
                    if (field.editable && !field.password)
                    {
                        field.value = value.value("value", std::string{});
                        field.selection_start = value.value("selectionStartUtf8", 0u);
                        field.selection_end = value.value("selectionEndUtf8", field.selection_start);
                        field.selection_start = std::min<std::uint32_t>(
                            field.selection_start, static_cast<std::uint32_t>(field.value.size()));
                        field.selection_end = std::min<std::uint32_t>(
                            field.selection_end, static_cast<std::uint32_t>(field.value.size()));
                    }
                }
            }
            callback(field);
        }) != 0;
}

bool cdp_client_update_focused_editable(const std::string& text,
                                        std::uint32_t caret_utf8_bytes,
                                        bool commit)
{
    if (!g_page_ready.load())
    {
        return false;
    }

    // JSON serialization safely quotes quotes, slashes, newlines and Unicode
    // before embedding the value into the Runtime.evaluate expression.
    const std::string serialized_text = Json(text).dump();
    const std::string expression =
        "(() => {"
        " const pin = window.__triPlayerKeyboardSelectionPin;"
        " if (pin) {"
        "   try { pin.el.removeEventListener('blur', pin.onBlur); } catch (_) {}"
        "   try { window.removeEventListener('blur', pin.onWindowBlur); } catch (_) {}"
        "   try { pin.el.removeAttribute('data-tri-player-keyboard-selection'); } catch (_) {}"
        " }"
        " window.__triPlayerKeyboardSelectionPin = null;"
        " const el = window.__triPlayerKeyboardTextTarget;"
        " if (!el || !el.isConnected || el.disabled || el.readOnly) return false;"
        " const isInput = el instanceof HTMLInputElement;"
        " const isTextarea = el instanceof HTMLTextAreaElement;"
        " if (!isInput && !isTextarea) return false;"
        " try { el.focus({ preventScroll: true }); } catch (_) { try { el.focus(); } catch (_) {} }"
        " const value = " + serialized_text + ";"
        " const proto = isInput ? HTMLInputElement.prototype : HTMLTextAreaElement.prototype;"
        " const descriptor = Object.getOwnPropertyDescriptor(proto, 'value');"
        " if (descriptor && descriptor.set) descriptor.set.call(el, value);"
        " else el.value = value;"
        " let caretUtf16 = 0;"
        " const caretBytes = Math.max(0, Math.min(" + std::to_string(caret_utf8_bytes) + ", new TextEncoder().encode(value).length));"
        " let consumedBytes = 0;"
        " for (const ch of value) {"
        "   const encodedLength = new TextEncoder().encode(ch).length;"
        "   if (consumedBytes + encodedLength > caretBytes) break;"
        "   consumedBytes += encodedLength; caretUtf16 += ch.length;"
        " }"
        " try { el.setSelectionRange(caretUtf16, caretUtf16); } catch (_) {}"
        " let event;"
        " try { event = new InputEvent('input', { bubbles: true, inputType: 'insertReplacementText', data: null }); }"
        " catch (_) { event = new Event('input', { bubbles: true }); }"
        " el.dispatchEvent(event);"
        " if (" + std::string(commit ? "true" : "false") + ")"
        "   el.dispatchEvent(new Event('change', { bubbles: true }));"
        " return true;"
        "})()";

    return queue_command("Runtime.evaluate",
        Json{{"expression", expression}, {"returnByValue", true}},
        current_session_id()) != 0;
}

bool cdp_client_press_enter_on_focused_editable(void)
{
    if (!g_page_ready.load())
    {
        return false;
    }

    const std::string session = current_session_id();
    if (session.empty())
    {
        return false;
    }

    // The value update is queued before this call by the UI thread. Send a
    // normal Enter key pair rather than synthesizing a form submit in JavaScript
    // so the page's native keyboard/form handlers get their expected events.
    const Json key_down = {
        {"type", "keyDown"}, {"key", "Enter"}, {"code", "Enter"},
        {"windowsVirtualKeyCode", 13}, {"nativeVirtualKeyCode", 13},
        {"text", "\r"}, {"unmodifiedText", "\r"}, {"modifiers", 0}
    };
    const Json key_up = {
        {"type", "keyUp"}, {"key", "Enter"}, {"code", "Enter"},
        {"windowsVirtualKeyCode", 13}, {"nativeVirtualKeyCode", 13},
        {"modifiers", 0}
    };
    return queue_command("Input.dispatchKeyEvent", key_down, session) != 0 &&
           queue_command("Input.dispatchKeyEvent", key_up, session) != 0;
}

bool cdp_client_set_capture_size(int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    width = std::clamp(width, 320, 4096);
    height = std::clamp(height, 240, 4096);
    const int previous_width = g_capture_max_width.exchange(width);
    const int previous_height = g_capture_max_height.exchange(height);

    if (!g_page_ready.load())
    {
        // Keep the requested capture cap. The page-attach callback will start
        // screencast after the real Chrome viewport is ready.
        return true;
    }

    const std::string session = current_session_id();
    if (session.empty())
    {
        return false;
    }

    const bool changed = (previous_width != width || previous_height != height);
    if (changed && g_screencast_started.exchange(false))
    {
        // Page.startScreencast's maximum dimensions only constrain output
        // rasterization. Native page viewport sizing is performed separately by
        // cdp_client_match_viewport_to_size after measuring the real CSS viewport.
        // Restart in command order with the new capture cap.
        queue_command("Page.stopScreencast", Json::object(), session);
        queue_start_screencast(session);
    }

    return true;
}

void cdp_client_set_screencast_active(bool enabled)
{
    if (enabled)
    {
        const bool was_requested = g_capture_requested.exchange(true);
        if (!was_requested)
        {
            g_capture_start_attempted.store(false);
        }
        g_wake.notify_all();
        return;
    }

    g_capture_requested.store(false);
    g_capture_start_attempted.store(false);

    // Stop the source worker asynchronously. The capture thread is joined
    // by the next start or by browser_capture_shutdown during app teardown,
    // never by the UI thread that toggles panel visibility.
    browser_capture_request_stop_stream();

    const bool stop_jpeg_screencast = g_screencast_started.exchange(false);
    if (stop_jpeg_screencast && g_page_ready.load())
    {
        const std::string session = current_session_id();
        if (!session.empty())
        {
            queue_command("Page.stopScreencast", Json::object(), session);
        }
    }
}
