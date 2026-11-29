#ifndef TRI_PLAYER_CDP_CLIENT_H
#define TRI_PLAYER_CDP_CLIENT_H

#include <cstdint>
#include <functional>
#include <string>

struct CdpFocusedEditableField
{
    bool editable = false;
    bool password = false;
    bool multiline = false;
    std::string value;
    // UTF-8 byte offsets corresponding to the DOM selection/caret.
    std::uint32_t selection_start = 0;
    std::uint32_t selection_end = 0;
};

using CdpFocusedEditableCallback =
    std::function<void(const CdpFocusedEditableField&)>;

// Starts the CDP worker. Discovery, HTTP polling and WebSocket I/O all happen
// off the UI thread. profile_directory is Chrome's user-data directory.
bool cdp_client_start(const std::wstring& profile_directory);
void cdp_client_stop(void);
// Requests a graceful Chrome shutdown over CDP before the process Job is used as fallback.
bool cdp_client_close_browser(void);

bool cdp_client_is_running(void);
bool cdp_client_is_connected(void);
bool cdp_client_is_page_ready(void);
bool cdp_client_is_loading(void);
bool cdp_client_get_viewport_size(int* width, int* height);
// Current top-level page CSS viewport and device-pixel ratio, measured in Chrome.
bool cdp_client_get_viewport_metrics(int* css_width, int* css_height, double* device_pixel_ratio);
// Maximum raster dimensions currently requested for Page.startScreencast.
void cdp_client_get_capture_size(int* width, int* height);
// Resizes the native Chrome window so its real page viewport matches the Browser
// panel's physical pixel dimensions. This never applies a device-metrics override.
bool cdp_client_match_viewport_to_size(int physical_width, int physical_height);
// True only after Chrome reports a real page viewport matching these physical pixels.
bool cdp_client_is_viewport_matched(int physical_width, int physical_height);

// Navigation and input primitives are used by the Browser panel toolbar and page.
bool cdp_client_navigate(const std::string& url);
bool cdp_client_go_back(void);
bool cdp_client_go_forward(void);
bool cdp_client_reload(void);
bool cdp_client_dispatch_mouse_event(const char* type, double x, double y,
                                     const char* button, int buttons,
                                     int click_count, int modifiers,
                                     double delta_x = 0.0, double delta_y = 0.0);
bool cdp_client_dispatch_key_event(const char* type, const char* key,
                                   const char* code, int virtual_key_code,
                                   int modifiers, bool auto_repeat = false);
bool cdp_client_insert_text(const std::string& text);
// Queries the currently focused top-level-page input/textarea asynchronously.
// The matching element is retained in the page until the next query/navigation
// so software-keyboard updates continue targeting it even if overlay focus moves.
bool cdp_client_query_focused_editable(CdpFocusedEditableCallback callback);
// Replaces the retained text field value and emits a bubbling input event so
// framework-controlled fields (for example React) observe the edit.
bool cdp_client_update_focused_editable(const std::string& text,
                                        std::uint32_t caret_utf8_bytes,
                                        bool commit = false);
// Sends a real CDP Enter key press to the retained single-line input element.
bool cdp_client_press_enter_on_focused_editable(void);
// Sets the maximum raster size for Page.startScreencast. This deliberately
// does not emulate or resize Chrome's native page viewport: the screencast must
// capture the complete content area that is actually visible in Chrome.
bool cdp_client_set_capture_size(int width, int height);
void cdp_client_set_screencast_active(bool enabled);

#endif
