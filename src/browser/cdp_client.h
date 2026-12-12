/*
 * browser/cdp_client.h - Asynchronous Chrome DevTools Protocol transport and page control.
 *
 * DESIGN / WHY A WORKER-DRIVEN CDP CLIENT
 * --------------------------------------
 * Chrome's DevTools endpoint is HTTP plus WebSocket traffic. Performing discovery,
 * polling, navigation, or screencast commands in the ImGui frame loop would make
 * rendering wait on local network/process timing. This client owns that traffic on
 * a worker and exposes non-blocking requests/state queries to the UI. It also stays
 * separate from chrome_launcher: one manages the process/window, this one manages
 * the page protocol and session.
 *
 * DATA TYPES
 * ----------
 * CdpFocusedEditableField is a snapshot of the focused top-level page input/textarea:
 * editable/password/multiline flags, visible value, and selection range. Selection
 * offsets are UTF-8 byte offsets, not UTF-16 code units or ImGui character indices.
 * CdpFocusedEditableCallback is invoked when the asynchronous query completes; do
 * not assume it runs inline with the original request.
 *
 * WORKER LIFECYCLE AND STATE
 * --------------------------
 * cdp_client_start(profile_directory)
 *   Starts discovery and the CDP worker for the dedicated Chrome profile. Returns
 *   whether startup could be initiated; connection/page readiness arrives later.
 *
 * cdp_client_stop()
 *   Stops the worker and releases protocol/session resources. Call before destroying
 *   state captured by callbacks or shutting down the Browser presentation.
 *
 * cdp_client_close_browser()
 *   Requests a graceful Chrome shutdown through CDP. The process Job object remains
 *   the launcher-level fallback if Chrome does not exit normally.
 *
 * cdp_client_is_running(), is_connected(), is_page_ready(), and is_loading()
 *   Expose different lifecycle states: worker alive, DevTools connected, usable page
 *   session attached, and current navigation/loading state. Do not collapse these
 *   into one boolean; a running worker does not guarantee a ready page.
 *
 * WEBXR HANDOFF
 * -------------
 * cdp_client_consume_webxr_events() consumes a bitmask of WebXR request, start,
 * end, and failure events reported by the page's main-world requestSession monitor.
 * The render thread owns the resulting OpenXR lifecycle transition.
 *
 * VIEWPORT / CAPTURE COORDINATION
 * -------------------------------
 * cdp_client_get_viewport_size() queries the actual Chrome page viewport.
 * Explicit VR resizing can request page and capture dimensions up to 8192 pixels per axis;
 * the first-open VR path does not request native Chrome window resizing.
 *
 * cdp_client_match_viewport_to_size(physical_width, physical_height, allow_offscreen_resize)
 * coordinates with chrome_launcher to resize the native Chrome window until the actual
 * page viewport matches the panel's physical pixel size. Offscreen sizing is reserved
 * for explicit VR resolution-grip changes. cdp_client_is_viewport_matched()
 * confirms the match. This intentionally resizes the real browser window instead
 * of applying a device-metrics emulation override, so captured pixels correspond
 * to what the native Chrome window actually displays.
 *
 * NAVIGATION AND INPUT
 * --------------------
 * cdp_client_navigate(), go_back(), go_forward(), and reload() enqueue ordinary
 * page navigation commands. dispatch_mouse_event() and dispatch_key_event() send
 * input events in page coordinates; insert_text() sends text through CDP's input
 * path. These are asynchronous protocol operations, not direct DOM calls.
 *
 * PAGE IMAGE INSPECTION
 * --------------------
 * cdp_client_inspect_page_images(callback) asynchronously enumerates the active page
 * image elements, records source/layout/visibility/lazy-load metadata, ranks likely
 * manga-page candidates, and reports the result without capturing or changing images.
 * cdp_client_capture_page_image(url, callback) retrieves the original response bytes
 * for an inspected image through the Network domain, or reads an accessible blob/data
 * URL in the page context. It does not screenshot, replace, or modify the webpage.
 * Both callbacks run asynchronously on the CDP response path.
 *
 * FOCUSED EDITABLE / SOFTWARE KEYBOARD
 * -----------------------------------
 * cdp_client_query_focused_editable(callback) asynchronously inspects the focused
 * top-level input/textarea and retains the matching DOM element in the page. This
 * pinning lets the in-app VR keyboard keep editing the original field even if the
 * overlay takes focus. A page-side highlight overlay keeps a captured text selection
 * visible while the keyboard is open and is removed when editing begins or the pin
 * is released. Password fields are identified separately so their contents are not
 * exposed as ordinary preview text.
 *
 * cdp_client_update_focused_editable(text, caret_utf8_bytes, commit) updates the
 * retained field, restores the caret from a UTF-8 byte offset, and dispatches a
 * bubbling input event so framework-controlled fields (such as React) observe it.
 * commit optionally emits a change event. cdp_client_press_enter_on_focused_editable()
 * sends a real CDP Enter key down/up pair so native page keyboard/form handlers run.
 *
 * SCREENCAST CONTROL
 * ------------------
 * cdp_client_set_capture_size(width, height) changes the maximum screencast raster
 * dimensions and restarts the screencast if required. It does not resize the native
 * page viewport. cdp_client_set_screencast_active(enabled) requests/ends screencast
 * activity based on Browser visibility; stopping is requested asynchronously so
 * the UI thread does not join a capture worker.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - Never block the render thread on HTTP/WebSocket work.
 * - Keep session-sensitive callbacks valid until cdp_client_stop() has completed.
 * - CSS viewport sizing and maximum screencast output size are separate controls.
 * - Caret/selection offsets crossing this interface are UTF-8 byte offsets.
 */
#ifndef TRI_PLAYER_CDP_CLIENT_H
#define TRI_PLAYER_CDP_CLIENT_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct CdpFocusedEditableField
{
    bool editable = false;
    bool password = false;
    bool multiline = false;

    std::string value;
    std::uint32_t selection_start = 0;
    std::uint32_t selection_end = 0;
};

using CdpFocusedEditableCallback =
    std::function<void(const CdpFocusedEditableField&)>;

struct CdpPageImageCandidate
{
    std::size_t dom_index = 0;
    std::string current_src;
    std::string src;
    std::string lazy_src;
    std::string srcset;
    std::string selected_src;
    std::string source_type;
    std::string alt;
    std::string title;
    std::string class_name;
    std::string element_id;
    int natural_width = 0;
    int natural_height = 0;
    double displayed_width = 0.0;
    double displayed_height = 0.0;
    double position_x = 0.0;
    double position_y = 0.0;
    bool visible = false;
    bool in_viewport = false;
    bool complete = false;
    bool lazy = false;
    int score = 0;
    bool accepted = false;
    bool selected = false;
    std::string ranking_reason;
};

struct CdpPageImageInspection
{
    std::string page_url;
    std::string page_title;
    int viewport_width = 0;
    int viewport_height = 0;
    std::size_t image_element_count = 0;
    std::vector<CdpPageImageCandidate> candidates;
    int selected_index = -1;
    std::string selection_reason;
    std::string error;
};

using CdpPageImageInspectionCallback =
    std::function<void(const CdpPageImageInspection&)>;

struct CdpPageImageCapture
{
    std::string image_url;
    std::string mime_type;
    std::vector<std::uint8_t> bytes;
    std::string error;
};

using CdpPageImageCaptureCallback =
    std::function<void(const CdpPageImageCapture&)>;

enum CdpWebXrEvent : std::uint32_t
{
    CdpWebXrEventRequest = 1u,
    CdpWebXrEventStarted = 2u,
    CdpWebXrEventEnded = 4u,
    CdpWebXrEventFailed = 8u
};

bool cdp_client_start(const std::wstring& profile_directory);
void cdp_client_stop(void);
bool cdp_client_close_browser(void);

bool cdp_client_is_running(void);
bool cdp_client_is_connected(void);
bool cdp_client_is_page_ready(void);
bool cdp_client_is_loading(void);
std::uint32_t cdp_client_consume_webxr_events(void);
bool cdp_client_get_viewport_size(int* width, int* height);
bool cdp_client_match_viewport_to_size(int physical_width, int physical_height,
                                       bool allow_offscreen_resize = false);
bool cdp_client_is_viewport_matched(int physical_width, int physical_height);

bool cdp_client_navigate(const std::string& url);
bool cdp_client_go_back(void);
bool cdp_client_go_forward(void);
bool cdp_client_reload(void);
bool cdp_client_inspect_page_images(CdpPageImageInspectionCallback callback);
bool cdp_client_capture_page_image(const std::string& image_url,
                                   std::size_t dom_index,
                                   CdpPageImageCaptureCallback callback);
bool cdp_client_dispatch_mouse_event(const char* type, double x, double y,
                                     const char* button, int buttons,
                                     int click_count, int modifiers,
                                     double delta_x = 0.0, double delta_y = 0.0);
bool cdp_client_set_focus_emulation_enabled(bool enabled);
bool cdp_client_dispatch_key_event(const char* type, const char* key,
                                   const char* code, int virtual_key_code,
                                   int modifiers, bool auto_repeat = false);
bool cdp_client_insert_text(const std::string& text);
bool cdp_client_query_focused_editable(CdpFocusedEditableCallback callback);
bool cdp_client_restore_focused_editable_selection(void);
bool cdp_client_release_focused_editable_selection(void);
bool cdp_client_update_focused_editable(const std::string& text,
                                        std::uint32_t caret_utf8_bytes,
                                        bool commit = false);

bool cdp_client_press_enter_on_focused_editable(void);
bool cdp_client_set_capture_size(int width, int height);
void cdp_client_set_screencast_active(bool enabled);

#endif
