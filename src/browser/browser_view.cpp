#include "browser/browser_view.h"

#include "imgui_internal.h" // ClearActiveID: release ImGui while the external VR keyboard owns text input.

#include "browser/chrome_launcher.h"
#include "browser/cdp_client.h"
#include "browser/browser_capture.h"
#include "browser/steamvr_keyboard_client.h"
#include "media/vr_session.h"
#include "net/buttplug_server.h"
#include "core/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace
{

std::mutex g_view_mutex;
std::atomic<bool> g_browser_open{false};
std::atomic<bool> g_page_input_focus{false};
std::atomic<bool> g_page_fullscreen{false};
std::atomic<bool> g_screencast_requested{false};
std::atomic<std::uint64_t> g_focused_editable_query_sequence{0};
std::mutex g_focused_editable_query_mutex;
bool g_focused_editable_query_ready = false;
CdpFocusedEditableField g_focused_editable_query_result;
// UI-thread-owned state identifying where the currently open SteamVR keyboard
// should send its live text. Address-bar handling remains a separate path.
bool g_web_keyboard_target_active = false;
bool g_web_keyboard_target_multiline = false;
bool g_web_keyboard_target_password = false;
std::string g_connection_status = "Chrome has not been started yet.";
std::string g_current_url = "about:blank";
std::string g_current_title;
char g_address_buffer[2048] = "about:blank";
bool g_address_initialized = false;
// Keep committed SteamVR keyboard text visible until Chrome reports the
// corresponding navigation. Otherwise the next frame can replace it with the
// previous URL before the CDP navigation event arrives.
bool g_keyboard_address_text_pending = false;
std::string g_keyboard_address_original_url;
bool g_suppress_ctrl_l_until_release = false;
bool g_suppress_ctrl_v_until_release = false;
bool g_mouse_captured[3] = {false, false, false};
// The address field must remain an ImGui text field while the trigger is held,
// otherwise a press immediately launches the external keyboard and prevents a
// drag-selection gesture. Open the keyboard only on the matching release.
bool g_address_pointer_captured = false;
// Keep a non-empty address-bar drag selection visibly selected while the
// companion SteamVR keyboard owns text input. Clear this on the first edit.
bool g_address_keyboard_selection_active = false;
// Live SteamVR text arrives outside ImGui's InputText callback. Reload the
// active address-widget state from g_address_buffer immediately before its
// next draw so the native selection can remain visible until the first edit.
bool g_address_input_buffer_needs_reload = false;
float g_last_mouse_x = -1.0f;
float g_last_mouse_y = -1.0f;
double g_last_page_mouse_x = 0.0;
double g_last_page_mouse_y = 0.0;
bool g_was_drawing_fullscreen_surface = false; // UI-thread owned
std::mutex g_pending_navigation_mutex;
std::string g_pending_navigation;
std::mutex g_site_bookmarks_mutex;
std::vector<BrowserBookmark> g_site_bookmarks;
bool g_site_bookmarks_loaded = false;
unsigned int g_bookmark_off_texture = 0;
unsigned int g_bookmarked_texture = 0;
unsigned int g_navigation_back_texture = 0;
unsigned int g_navigation_forward_texture = 0;
unsigned int g_navigation_refresh_texture = 0;
bool g_browser_diagnostics_visible = false; // UI-thread owned

std::filesystem::path browser_bookmarks_file(void)
{
    wchar_t executable_path[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, executable_path,
                                             static_cast<DWORD>(std::size(executable_path)));
    if (length > 0 && length < std::size(executable_path))
    {
        return std::filesystem::path(executable_path).parent_path() / L"browser_bookmarks.txt";
    }
    return std::filesystem::path(L"browser_bookmarks.txt");
}

std::string fallback_bookmark_title(const std::string& url)
{
    const size_t scheme = url.find("://");
    const size_t host_start = scheme == std::string::npos ? 0 : scheme + 3;
    const size_t host_end = url.find_first_of("/?#", host_start);
    std::string host = url.substr(host_start,
        host_end == std::string::npos ? std::string::npos : host_end - host_start);
    if (host.empty())
    {
        host = "Saved website";
    }
    return host;
}

// Dear ImGui reports selection positions in its internal ImWchar units,
// while the companion SteamVR keyboard uses UTF-8 byte offsets. Convert the
// index without splitting a multi-byte character (or a UTF-16 surrogate pair).
std::uint32_t utf8_byte_offset_from_imgui_index(const char* text, int imgui_index)
{
    if (!text || imgui_index <= 0)
    {
        return 0;
    }

    const auto* cursor = reinterpret_cast<const unsigned char*>(text);
    int consumed_units = 0;
    while (*cursor && consumed_units < imgui_index)
    {
        std::uint32_t codepoint = 0;
        std::size_t byte_count = 1;
        if ((*cursor & 0xE0u) == 0xC0u)
        {
            codepoint = *cursor & 0x1Fu;
            byte_count = 2;
        }
        else if ((*cursor & 0xF0u) == 0xE0u)
        {
            codepoint = *cursor & 0x0Fu;
            byte_count = 3;
        }
        else if ((*cursor & 0xF8u) == 0xF0u)
        {
            codepoint = *cursor & 0x07u;
            byte_count = 4;
        }
        else
        {
            codepoint = *cursor;
        }

        for (std::size_t i = 1; i < byte_count && cursor[i]; ++i)
        {
            codepoint = (codepoint << 6) | (cursor[i] & 0x3Fu);
        }

        const int wchar_units = sizeof(ImWchar) >= 4 ? 1 : (codepoint > 0xFFFFu ? 2 : 1);
        if (consumed_units + wchar_units > imgui_index)
        {
            break;
        }
        cursor += byte_count;
        consumed_units += wchar_units;
    }
    return static_cast<std::uint32_t>(cursor - reinterpret_cast<const unsigned char*>(text));
}

std::string one_line_title(std::string title)
{
    for (char& c : title)
    {
        if (c == '\r' || c == '\n' || c == '\t')
        {
            c = ' ';
        }
    }
    const size_t first = title.find_first_not_of(" \t");
    if (first == std::string::npos)
    {
        return {};
    }
    const size_t last = title.find_last_not_of(" \t");
    return title.substr(first, last - first + 1);
}

void load_site_bookmarks_locked(void)
{
    if (g_site_bookmarks_loaded)
    {
        return;
    }
    g_site_bookmarks_loaded = true;

    std::ifstream file(browser_bookmarks_file(), std::ios::binary);
    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.empty())
        {
            continue;
        }

        std::istringstream row(line);
        BrowserBookmark bookmark;
        if (row.peek() == '"')
        {
            row >> std::quoted(bookmark.title) >> std::quoted(bookmark.url);
        }
        else
        {
            // Backward-compatible fallback for a simple one-URL-per-line file.
            bookmark.url = line;
            bookmark.title = fallback_bookmark_title(bookmark.url);
        }

        if (bookmark.url.rfind("http://", 0) == 0 || bookmark.url.rfind("https://", 0) == 0)
        {
            bookmark.title = one_line_title(bookmark.title);
            if (bookmark.title.empty())
            {
                bookmark.title = fallback_bookmark_title(bookmark.url);
            }
            const auto duplicate = std::find_if(g_site_bookmarks.begin(), g_site_bookmarks.end(),
                [&bookmark](const BrowserBookmark& existing) { return existing.url == bookmark.url; });
            if (duplicate == g_site_bookmarks.end())
            {
                g_site_bookmarks.push_back(std::move(bookmark));
            }
        }
    }
}

void save_site_bookmarks_locked(void)
{
    const std::filesystem::path path = browser_bookmarks_file();
    const std::filesystem::path temporary = path.wstring() + L".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file)
    {
        return;
    }
    for (const BrowserBookmark& bookmark : g_site_bookmarks)
    {
        file << std::quoted(one_line_title(bookmark.title)) << ' '
             << std::quoted(bookmark.url) << '\n';
    }
    file.close();
    if (!file)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return;
    }

    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    if (error)
    {
        // Windows rename does not replace an existing destination. Fall back to
        // a direct rewrite if the prior file already exists.
        std::filesystem::remove(path, error);
        error.clear();
        std::filesystem::rename(temporary, path, error);
    }
}

bool is_bookmarkable_url(const std::string& url)
{
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

std::string wide_to_utf8(const std::wstring& value)
{
    if (value.empty())
    {
        return {};
    }
    const int required = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
                                              nullptr, 0, nullptr, nullptr);
    if (required <= 1)
    {
        return {};
    }
    std::string result(static_cast<size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
                        result.data(), required, nullptr, nullptr);
    result.resize(static_cast<size_t>(required - 1));
    return result;
}

void set_local_status(const std::string& status)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    g_connection_status = status;
}

void invalidate_focused_editable_query(void)
{
    g_focused_editable_query_sequence.fetch_add(1);
    std::lock_guard<std::mutex> lock(g_focused_editable_query_mutex);
    g_focused_editable_query_ready = false;
    g_focused_editable_query_result = {};
}

void queue_focused_editable_query(void)
{
    g_web_keyboard_target_active = false;
    g_web_keyboard_target_multiline = false;
    g_web_keyboard_target_password = false;
    const std::uint64_t sequence = g_focused_editable_query_sequence.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(g_focused_editable_query_mutex);
        g_focused_editable_query_ready = false;
        g_focused_editable_query_result = {};
    }

    if (!cdp_client_query_focused_editable(
        [sequence](const CdpFocusedEditableField& field)
        {
            std::lock_guard<std::mutex> lock(g_focused_editable_query_mutex);
            if (sequence != g_focused_editable_query_sequence.load())
            {
                return;
            }
            g_focused_editable_query_result = field;
            g_focused_editable_query_ready = true;
        }))
    {
        set_local_status("Could not inspect the focused webpage field.");
    }
}

void process_focused_editable_query(BrowserRenderSurface surface)
{
    if (surface != BrowserRenderSurface::VR)
    {
        invalidate_focused_editable_query();
        return;
    }

    CdpFocusedEditableField field;
    {
        std::lock_guard<std::mutex> lock(g_focused_editable_query_mutex);
        if (!g_focused_editable_query_ready)
        {
            return;
        }
        field = std::move(g_focused_editable_query_result);
        g_focused_editable_query_result = {};
        g_focused_editable_query_ready = false;
    }

    g_web_keyboard_target_active = false;
    g_web_keyboard_target_multiline = false;
    g_web_keyboard_target_password = false;
    if (!field.editable)
    {
        app_log("browser", "VR pointer release did not leave a supported input/textarea focused");
        return;
    }

    if (field.value.size() > 4096)
    {
        set_local_status("This webpage field is too long for the SteamVR keyboard (maximum 4096 bytes).");
        return;
    }

    steamvr_keyboard::KeyboardAnchor keyboard_anchor{};
    const bool have_browser_pose =
        vr_session_get_panel_pose(keyboard_anchor.panel_position,
                                  keyboard_anchor.panel_orientation_xyzw) &&
        vr_session_get_head_pose(keyboard_anchor.head_position,
                                 keyboard_anchor.head_orientation_xyzw);

    app_log("browser", "VR editable field selected: %zu bytes, selection [%u, %u], %s%s",
            field.value.size(), field.selection_start, field.selection_end,
            field.password ? "password" : "text",
            field.multiline ? ", multiline" : "");

    // Password values are deliberately never read from the page or seeded
    // into the system keyboard. OpenVR's password mode masks newly entered text.
    const std::string initial_text = field.password ? std::string{} : field.value;
    if (steamvr_keyboard::request(initial_text,
                                  have_browser_pose ? &keyboard_anchor : nullptr,
                                  field.multiline, field.password,
                                  field.password ? 0u : field.selection_start,
                                  field.password ? 0u : field.selection_end))
    {
        g_web_keyboard_target_active = true;
        g_web_keyboard_target_multiline = field.multiline;
        g_web_keyboard_target_password = field.password;
        g_page_input_focus.store(false);
        set_local_status(field.password
            ? "Opening the SteamVR keyboard for a password field..."
            : (field.multiline
                ? "Opening the SteamVR keyboard for a multiline webpage field..."
                : "Opening the SteamVR keyboard for a webpage text field..."));
    }
    else
    {
        set_local_status("The SteamVR keyboard request could not be queued for this webpage field.");
    }
}

void start_browser_session(void)
{
    std::string buttplug_error;
    if (!buttplug_server::start(buttplug_server::kDefaultPort, &buttplug_error))
    {
        set_local_status("Intiface server could not start: " + buttplug_error);
    }

    if (!chrome_launcher_is_running())
    {
        std::wstring error;
        if (!chrome_launcher_start(error))
        {
            set_local_status(wide_to_utf8(error));
            return;
        }
    }

    if (!cdp_client_is_running())
    {
        const std::wstring profile_directory = chrome_launcher_get_profile_directory();
        set_local_status("Chrome launched. Waiting for its DevTools connection...");
        if (!cdp_client_start(profile_directory))
        {
            set_local_status("Could not start the Chrome DevTools connection worker.");
            return;
        }
    }
}

std::string connection_status_copy(void)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    return g_connection_status;
}

std::string current_url_copy(void)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    return g_current_url;
}

std::string current_title_copy(void)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    return g_current_title;
}

const char* render_surface_label(BrowserRenderSurface surface)
{
    switch (surface)
    {
    case BrowserRenderSurface::Desktop: return "DESKTOP";
    case BrowserRenderSurface::DesktopFullscreen: return "DESKTOP FULLSCREEN";
    case BrowserRenderSurface::VR: return "VR";
    }
    return "UNKNOWN";
}

struct BrowserRenderMetrics
{
    int canvas_width = 0;
    int canvas_height = 0;
    int panel_logical_width = 0;
    int panel_logical_height = 0;
    int panel_pixel_width = 0;
    int panel_pixel_height = 0;
    int chrome_css_width = 0;
    int chrome_css_height = 0;
    int capture_limit_width = 0;
    int capture_limit_height = 0;
    int texture_width = 0;
    int texture_height = 0;
    double framebuffer_scale_x = 1.0;
    double framebuffer_scale_y = 1.0;
    double dpr = 1.0;
    double decode_ms = 0.0;
    double upload_ms = 0.0;
    double upload_interval_ms = 0.0;
    double frame_age_ms = 0.0;
    std::uint64_t decoded_frames = 0;
    std::uint64_t uploaded_frames = 0;
    bool using_wgc = false;
};

BrowserRenderMetrics collect_browser_render_metrics(ImVec2 image_size)
{
    BrowserRenderMetrics metrics;
    const ImGuiIO& io = ImGui::GetIO();
    metrics.canvas_width = static_cast<int>(std::lround(io.DisplaySize.x));
    metrics.canvas_height = static_cast<int>(std::lround(io.DisplaySize.y));
    metrics.panel_logical_width = static_cast<int>(std::lround(image_size.x));
    metrics.panel_logical_height = static_cast<int>(std::lround(image_size.y));
    metrics.framebuffer_scale_x = std::max(0.1f, io.DisplayFramebufferScale.x);
    metrics.framebuffer_scale_y = std::max(0.1f, io.DisplayFramebufferScale.y);
    metrics.panel_pixel_width = static_cast<int>(std::lround(image_size.x * metrics.framebuffer_scale_x));
    metrics.panel_pixel_height = static_cast<int>(std::lround(image_size.y * metrics.framebuffer_scale_y));
    cdp_client_get_viewport_metrics(&metrics.chrome_css_width,
                                    &metrics.chrome_css_height, &metrics.dpr);
    cdp_client_get_capture_size(&metrics.capture_limit_width, &metrics.capture_limit_height);
    BrowserCaptureDiagnostics capture{};
    browser_capture_get_diagnostics(&capture);
    metrics.texture_width = capture.texture_width;
    metrics.texture_height = capture.texture_height;
    metrics.decode_ms = capture.decode_ms;
    metrics.upload_ms = capture.upload_ms;
    metrics.upload_interval_ms = capture.upload_interval_ms;
    metrics.frame_age_ms = capture.frame_age_ms;
    metrics.decoded_frames = capture.decoded_frames;
    metrics.uploaded_frames = capture.uploaded_frames;
    metrics.using_wgc = capture.using_wgc;
    return metrics;
}

void format_browser_render_metrics(const BrowserRenderMetrics& m,
                                   BrowserRenderSurface surface,
                                   char* output, size_t output_size)
{
    if (!output || output_size == 0)
    {
        return;
    }
    const double chrome_device_width = m.chrome_css_width * m.dpr;
    const double chrome_device_height = m.chrome_css_height * m.dpr;
    const double horizontal_scale = m.panel_pixel_width > 0 && m.texture_width > 0
        ? static_cast<double>(m.panel_pixel_width) / m.texture_width : 0.0;
    const double vertical_scale = m.panel_pixel_height > 0 && m.texture_height > 0
        ? static_cast<double>(m.panel_pixel_height) / m.texture_height : 0.0;
    const double upload_fps = m.upload_interval_ms > 0.01 ? 1000.0 / m.upload_interval_ms : 0.0;
    const double panel_aspect = m.panel_pixel_height > 0
        ? static_cast<double>(m.panel_pixel_width) / m.panel_pixel_height : 0.0;
    const double texture_aspect = m.texture_height > 0
        ? static_cast<double>(m.texture_width) / m.texture_height : 0.0;
    std::snprintf(output, output_size,
        "%s | Canvas %dx%d logical | Panel %dx%d logical / %dx%d device px\n"
        "Chrome %dx%d CSS @ %.2fx = %.0fx%.0f device px | Capture cap %dx%d | Texture %dx%d\n"
        "Display/texture %.3fx %.3fx | Aspect panel/texture %.3f/%.3f | %s %.2f ms | GL upload %.2f ms\n"
        "Frame age %.1f ms | %.1f fps | frames captured/uploaded %llu/%llu | %s",
        render_surface_label(surface), m.canvas_width, m.canvas_height,
        m.panel_logical_width, m.panel_logical_height,
        m.panel_pixel_width, m.panel_pixel_height,
        m.chrome_css_width, m.chrome_css_height, m.dpr,
        chrome_device_width, chrome_device_height,
        m.capture_limit_width, m.capture_limit_height,
        m.texture_width, m.texture_height,
        horizontal_scale, vertical_scale, panel_aspect, texture_aspect,
        m.using_wgc ? "WGC copy" : "JPEG decode", m.decode_ms,
        m.upload_ms, m.frame_age_ms, upload_fps,
        static_cast<unsigned long long>(m.decoded_frames),
        static_cast<unsigned long long>(m.uploaded_frames),
        m.using_wgc ? "WGC BGRA" : "JPEG q95 fallback");
}

struct BrowserRenderLogState
{
    BrowserRenderMetrics last{};
    bool initialized = false;
    std::chrono::steady_clock::time_point last_log{};
};

void log_browser_render_metrics(const BrowserRenderMetrics& m, BrowserRenderSurface surface)
{
    static BrowserRenderLogState states[3];
    const size_t index = surface == BrowserRenderSurface::Desktop ? 0u :
                         surface == BrowserRenderSurface::DesktopFullscreen ? 1u : 2u;
    BrowserRenderLogState& state = states[index];
    const auto now = std::chrono::steady_clock::now();
    const bool dimensions_changed = !state.initialized ||
        m.canvas_width != state.last.canvas_width || m.canvas_height != state.last.canvas_height ||
        m.panel_pixel_width != state.last.panel_pixel_width || m.panel_pixel_height != state.last.panel_pixel_height ||
        m.chrome_css_width != state.last.chrome_css_width || m.chrome_css_height != state.last.chrome_css_height ||
        std::fabs(m.dpr - state.last.dpr) > 0.01 ||
        m.capture_limit_width != state.last.capture_limit_width ||
        m.capture_limit_height != state.last.capture_limit_height ||
        m.texture_width != state.last.texture_width || m.texture_height != state.last.texture_height ||
        m.using_wgc != state.last.using_wgc;
    const bool periodic = state.last_log.time_since_epoch().count() == 0 ||
        now - state.last_log >= std::chrono::seconds(5);
    if (!dimensions_changed && !periodic)
    {
        return;
    }

    char diagnostic_text[768] = {};
    format_browser_render_metrics(m, surface, diagnostic_text, sizeof(diagnostic_text));
    app_log("browser", "Render diagnostics: %s", diagnostic_text);
    state.last = m;
    state.initialized = true;
    state.last_log = now;
}

void draw_browser_render_diagnostics(ImVec2 image_min, ImVec2 image_size,
                                     BrowserRenderSurface surface)
{
    const BrowserRenderMetrics metrics = collect_browser_render_metrics(image_size);
    log_browser_render_metrics(metrics, surface);
    if (!g_browser_diagnostics_visible)
    {
        return;
    }

    char diagnostic_text[768] = {};
    format_browser_render_metrics(metrics, surface, diagnostic_text, sizeof(diagnostic_text));
    const float max_width = std::max(300.0f, std::min(image_size.x - 16.0f, 1120.0f));
    const ImVec2 text_size = ImGui::CalcTextSize(diagnostic_text, nullptr, false, max_width - 16.0f);
    const ImVec2 box_min(image_min.x + 8.0f, image_min.y + 8.0f);
    const ImVec2 box_max(box_min.x + std::min(max_width, text_size.x + 18.0f),
                         box_min.y + text_size.y + 14.0f);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(box_min, box_max, IM_COL32(8, 12, 18, 225), 5.0f);
    draw_list->AddRect(box_min, box_max, IM_COL32(110, 145, 175, 200), 5.0f);
    draw_list->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                       ImVec2(box_min.x + 8.0f, box_min.y + 7.0f),
                       IM_COL32(230, 238, 245, 255), diagnostic_text, nullptr,
                       max_width - 16.0f);
}

void update_capture_size_from_panel_size(const ImVec2& available_size, bool resize_chrome_window = true)
{
    const ImGuiIO& io = ImGui::GetIO();
    const float framebuffer_scale_x = std::max(0.1f, io.DisplayFramebufferScale.x);
    const float framebuffer_scale_y = std::max(0.1f, io.DisplayFramebufferScale.y);
    const int width = std::clamp(static_cast<int>(std::lround(available_size.x * framebuffer_scale_x)), 320, 4096);
    const int height = std::clamp(static_cast<int>(std::lround(available_size.y * framebuffer_scale_y)), 240, 4096);

    static int pending_width = 0;
    static int pending_height = 0;
    static int capture_width_applied = 0;
    static int capture_height_applied = 0;
    static bool page_was_ready = false;
    static auto pending_since = std::chrono::steady_clock::now();
    static auto last_viewport_request = std::chrono::steady_clock::time_point{};

    const auto now = std::chrono::steady_clock::now();
    const bool page_ready = cdp_client_is_page_ready();
    if (!page_ready)
    {
        // A reconnect needs a fresh capture-size and viewport synchronization pass.
        page_was_ready = false;
        last_viewport_request = std::chrono::steady_clock::time_point{};
        return;
    }

    if (width != pending_width || height != pending_height)
    {
        pending_width = width;
        pending_height = height;
        pending_since = now;
        last_viewport_request = std::chrono::steady_clock::time_point{};
        return;
    }

    if (!page_was_ready)
    {
        page_was_ready = true;
        capture_width_applied = 0;
        capture_height_applied = 0;
        pending_since = now;
        last_viewport_request = std::chrono::steady_clock::time_point{};
        return;
    }

    // Wait for fullscreen/window animations and ImGui layout to settle before
    // requesting Chrome's native window resize.
    if (now - pending_since < std::chrono::milliseconds(180))
    {
        return;
    }

    if (width != capture_width_applied || height != capture_height_applied)
    {
        if (cdp_client_set_capture_size(width, height))
        {
            capture_width_applied = width;
            capture_height_applied = height;
        }
    }

    // While the website owns fullscreen, Chrome's native window is already in
    // its fullscreen presentation. Only resize the screencast raster to the
    // Tri_Player client area; never fight Chrome's fullscreen window state.
    if (resize_chrome_window)
    {
        // A queued CDP request is not proof that Windows actually resized Chrome.
        // Keep retrying at a bounded rate until Runtime.evaluate confirms that the
        // page's real innerWidth/innerHeight (including DPR) match the panel.
        if (!cdp_client_is_viewport_matched(width, height) &&
            (last_viewport_request.time_since_epoch().count() == 0 ||
             now - last_viewport_request >= std::chrono::milliseconds(600)))
        {
            if (cdp_client_match_viewport_to_size(width, height))
            {
                last_viewport_request = now;
            }
            else
            {
                // If CDP is temporarily not ready, retry without marking the target applied.
                last_viewport_request = now - std::chrono::milliseconds(600);
            }
        }
    }
}

std::string trim_ascii(const std::string& value)
{
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return {};
    }
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string percent_encode_query(const std::string& value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size() * 3);
    for (char raw_character : value)
    {
        const unsigned char c = static_cast<unsigned char>(raw_character);
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                                c == '.' || c == '~';
        if (unreserved)
        {
            encoded.push_back(static_cast<char>(c));
        }
        else
        {
            encoded.push_back('%');
            encoded.push_back(hex[(c >> 4) & 0x0f]);
            encoded.push_back(hex[c & 0x0f]);
        }
    }
    return encoded;
}

std::string normalize_navigation_text(const char* raw_text)
{
    const std::string value = trim_ascii(raw_text ? raw_text : "");
    if (value.empty())
    {
        return {};
    }

    std::string lower_value = value;
    std::transform(lower_value.begin(), lower_value.end(), lower_value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto starts_with = [&lower_value](const char* prefix)
    {
        return lower_value.rfind(prefix, 0) == 0;
    };
    if (starts_with("http://") || starts_with("https://") ||
        starts_with("file://") || starts_with("about:") ||
        starts_with("chrome://"))
    {
        return value;
    }

    const bool contains_whitespace = value.find_first_of(" \t\r\n") != std::string::npos;
    const bool looks_like_host = value == "localhost" || value.find('.') != std::string::npos ||
                                 value.find(':') != std::string::npos;
    if (!contains_whitespace && looks_like_host)
    {
        return "https://" + value;
    }

    return "https://duckduckgo.com/?q=" + percent_encode_query(value);
}

void append_utf8(std::string& output, std::uint32_t codepoint)
{
    if (codepoint <= 0x7f)
    {
        output.push_back(static_cast<char>(codepoint));
    }
    else if (codepoint <= 0x7ff)
    {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
    else if (codepoint <= 0xffff)
    {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
    else if (codepoint <= 0x10ffff)
    {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
}

std::string queued_text_as_utf8(const ImGuiIO& io)
{
    std::string text;
    for (int i = 0; i < io.InputQueueCharacters.Size; ++i)
    {
        std::uint32_t cp = static_cast<std::uint32_t>(io.InputQueueCharacters[i]);
        if (cp < 0x20 || cp == 0x7f)
        {
            continue;
        }
        // Support UTF-16 surrogate pairs when this build uses 16-bit ImWchar.
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < io.InputQueueCharacters.Size)
        {
            const std::uint32_t low = static_cast<std::uint32_t>(io.InputQueueCharacters[i + 1]);
            if (low >= 0xdc00 && low <= 0xdfff)
            {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                ++i;
            }
        }
        append_utf8(text, cp);
    }
    return text;
}

std::string read_clipboard_utf8()
{
    if (!OpenClipboard(nullptr))
    {
        return {};
    }

    std::string result;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (data)
    {
        const wchar_t* wide = static_cast<const wchar_t*>(GlobalLock(data));
        if (wide)
        {
            result = wide_to_utf8(wide);
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return result;
}

int current_modifiers(const ImGuiIO& io)
{
    // CDP: Alt=1, Ctrl=2, Meta=4, Shift=8.
    return (io.KeyAlt ? 1 : 0) | (io.KeyCtrl ? 2 : 0) |
           (io.KeySuper ? 4 : 0) | (io.KeyShift ? 8 : 0);
}

struct BrowserKeySpec
{
    ImGuiKey imgui_key;
    const char* key;
    const char* code;
    int virtual_key;
};

const BrowserKeySpec* browser_key_map(size_t& count)
{
    static const BrowserKeySpec keys[] = {
        {ImGuiKey_Tab, "Tab", "Tab", VK_TAB},
        {ImGuiKey_LeftArrow, "ArrowLeft", "ArrowLeft", VK_LEFT},
        {ImGuiKey_RightArrow, "ArrowRight", "ArrowRight", VK_RIGHT},
        {ImGuiKey_UpArrow, "ArrowUp", "ArrowUp", VK_UP},
        {ImGuiKey_DownArrow, "ArrowDown", "ArrowDown", VK_DOWN},
        {ImGuiKey_PageUp, "PageUp", "PageUp", VK_PRIOR},
        {ImGuiKey_PageDown, "PageDown", "PageDown", VK_NEXT},
        {ImGuiKey_Home, "Home", "Home", VK_HOME},
        {ImGuiKey_End, "End", "End", VK_END},
        {ImGuiKey_Insert, "Insert", "Insert", VK_INSERT},
        {ImGuiKey_Delete, "Delete", "Delete", VK_DELETE},
        {ImGuiKey_Backspace, "Backspace", "Backspace", VK_BACK},
        {ImGuiKey_Space, " ", "Space", VK_SPACE},
        {ImGuiKey_Enter, "Enter", "Enter", VK_RETURN},
        {ImGuiKey_Escape, "Escape", "Escape", VK_ESCAPE},
        {ImGuiKey_LeftCtrl, "Control", "ControlLeft", VK_CONTROL},
        {ImGuiKey_RightCtrl, "Control", "ControlRight", VK_CONTROL},
        {ImGuiKey_LeftShift, "Shift", "ShiftLeft", VK_SHIFT},
        {ImGuiKey_RightShift, "Shift", "ShiftRight", VK_SHIFT},
        {ImGuiKey_LeftAlt, "Alt", "AltLeft", VK_MENU},
        {ImGuiKey_RightAlt, "Alt", "AltRight", VK_MENU},
        {ImGuiKey_LeftSuper, "Meta", "MetaLeft", VK_LWIN},
        {ImGuiKey_RightSuper, "Meta", "MetaRight", VK_RWIN},
        {ImGuiKey_0, "0", "Digit0", '0'}, {ImGuiKey_1, "1", "Digit1", '1'},
        {ImGuiKey_2, "2", "Digit2", '2'}, {ImGuiKey_3, "3", "Digit3", '3'},
        {ImGuiKey_4, "4", "Digit4", '4'}, {ImGuiKey_5, "5", "Digit5", '5'},
        {ImGuiKey_6, "6", "Digit6", '6'}, {ImGuiKey_7, "7", "Digit7", '7'},
        {ImGuiKey_8, "8", "Digit8", '8'}, {ImGuiKey_9, "9", "Digit9", '9'},
        {ImGuiKey_A, "a", "KeyA", 'A'}, {ImGuiKey_B, "b", "KeyB", 'B'},
        {ImGuiKey_C, "c", "KeyC", 'C'}, {ImGuiKey_D, "d", "KeyD", 'D'},
        {ImGuiKey_E, "e", "KeyE", 'E'}, {ImGuiKey_F, "f", "KeyF", 'F'},
        {ImGuiKey_G, "g", "KeyG", 'G'}, {ImGuiKey_H, "h", "KeyH", 'H'},
        {ImGuiKey_I, "i", "KeyI", 'I'}, {ImGuiKey_J, "j", "KeyJ", 'J'},
        {ImGuiKey_K, "k", "KeyK", 'K'}, {ImGuiKey_L, "l", "KeyL", 'L'},
        {ImGuiKey_M, "m", "KeyM", 'M'}, {ImGuiKey_N, "n", "KeyN", 'N'},
        {ImGuiKey_O, "o", "KeyO", 'O'}, {ImGuiKey_P, "p", "KeyP", 'P'},
        {ImGuiKey_Q, "q", "KeyQ", 'Q'}, {ImGuiKey_R, "r", "KeyR", 'R'},
        {ImGuiKey_S, "s", "KeyS", 'S'}, {ImGuiKey_T, "t", "KeyT", 'T'},
        {ImGuiKey_U, "u", "KeyU", 'U'}, {ImGuiKey_V, "v", "KeyV", 'V'},
        {ImGuiKey_W, "w", "KeyW", 'W'}, {ImGuiKey_X, "x", "KeyX", 'X'},
        {ImGuiKey_Y, "y", "KeyY", 'Y'}, {ImGuiKey_Z, "z", "KeyZ", 'Z'},
        {ImGuiKey_F1, "F1", "F1", VK_F1}, {ImGuiKey_F2, "F2", "F2", VK_F1 + 1},
        {ImGuiKey_F3, "F3", "F3", VK_F1 + 2}, {ImGuiKey_F4, "F4", "F4", VK_F1 + 3},
        {ImGuiKey_F5, "F5", "F5", VK_F1 + 4}, {ImGuiKey_F6, "F6", "F6", VK_F1 + 5},
        {ImGuiKey_F7, "F7", "F7", VK_F1 + 6}, {ImGuiKey_F8, "F8", "F8", VK_F1 + 7},
        {ImGuiKey_F9, "F9", "F9", VK_F1 + 8}, {ImGuiKey_F10, "F10", "F10", VK_F1 + 9},
        {ImGuiKey_F11, "F11", "F11", VK_F1 + 10}, {ImGuiKey_F12, "F12", "F12", VK_F1 + 11},
        {ImGuiKey_Apostrophe, "'", "Quote", VK_OEM_7},
        {ImGuiKey_Comma, ",", "Comma", VK_OEM_COMMA},
        {ImGuiKey_Minus, "-", "Minus", VK_OEM_MINUS},
        {ImGuiKey_Period, ".", "Period", VK_OEM_PERIOD},
        {ImGuiKey_Slash, "/", "Slash", VK_OEM_2},
        {ImGuiKey_Semicolon, ";", "Semicolon", VK_OEM_1},
        {ImGuiKey_Equal, "=", "Equal", VK_OEM_PLUS},
        {ImGuiKey_LeftBracket, "[", "BracketLeft", VK_OEM_4},
        {ImGuiKey_Backslash, "\\", "Backslash", VK_OEM_5},
        {ImGuiKey_RightBracket, "]", "BracketRight", VK_OEM_6},
        {ImGuiKey_GraveAccent, "`", "Backquote", VK_OEM_3},
        {ImGuiKey_KeypadEnter, "Enter", "NumpadEnter", VK_RETURN},
        {ImGuiKey_KeypadDecimal, ".", "NumpadDecimal", VK_DECIMAL},
        {ImGuiKey_KeypadDivide, "/", "NumpadDivide", VK_DIVIDE},
        {ImGuiKey_KeypadMultiply, "*", "NumpadMultiply", VK_MULTIPLY},
        {ImGuiKey_KeypadSubtract, "-", "NumpadSubtract", VK_SUBTRACT},
        {ImGuiKey_KeypadAdd, "+", "NumpadAdd", VK_ADD}
    };
    count = sizeof(keys) / sizeof(keys[0]);
    return keys;
}

std::string key_value_for_event(const BrowserKeySpec& key, bool shift)
{
    const std::string base = key.key;
    if (!shift || base.size() != 1)
    {
        return base;
    }
    const char c = base[0];
    if (c >= 'a' && c <= 'z')
    {
        return std::string(1, static_cast<char>(c - 'a' + 'A'));
    }
    static const char* unshifted = "1234567890-=[]\\;',./`";
    static const char* shifted   = "!@#$%^&*()_+{}|:\"<>?~";
    const char* found = std::strchr(unshifted, c);
    if (found)
    {
        const size_t index = static_cast<size_t>(found - unshifted);
        return std::string(1, shifted[index]);
    }
    return base;
}

void dispatch_page_keyboard(ImGuiIO& io)
{
    if (!g_page_input_focus.load() || !cdp_client_is_page_ready())
    {
        return;
    }

    const int modifiers = current_modifiers(io);
    const bool ctrl_l_pressed = io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_L, false);
    if (ctrl_l_pressed)
    {
        g_suppress_ctrl_l_until_release = true;
        g_page_input_focus.store(false);
        return;
    }

    const bool ctrl_v_pressed = io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false);
    if (ctrl_v_pressed)
    {
        g_suppress_ctrl_v_until_release = true;
        const std::string clipboard_text = read_clipboard_utf8();
        if (!clipboard_text.empty())
        {
            cdp_client_insert_text(clipboard_text);
        }
    }

    size_t key_count = 0;
    const BrowserKeySpec* keys = browser_key_map(key_count);
    for (size_t i = 0; i < key_count; ++i)
    {
        const BrowserKeySpec& key = keys[i];
        const bool suppress_l = key.imgui_key == ImGuiKey_L && g_suppress_ctrl_l_until_release;
        const bool suppress_v = key.imgui_key == ImGuiKey_V && g_suppress_ctrl_v_until_release;
        if (!suppress_l && !suppress_v && ImGui::IsKeyPressed(key.imgui_key, true))
        {
            const bool repeat = !ImGui::IsKeyPressed(key.imgui_key, false);
            const std::string key_value = key_value_for_event(key, io.KeyShift);
            cdp_client_dispatch_key_event("keyDown", key_value.c_str(), key.code,
                                          key.virtual_key, modifiers, repeat);
        }
        if (ImGui::IsKeyReleased(key.imgui_key))
        {
            if (!suppress_l && !suppress_v)
            {
                const std::string key_value = key_value_for_event(key, io.KeyShift);
                cdp_client_dispatch_key_event("keyUp", key_value.c_str(), key.code,
                                              key.virtual_key, modifiers, false);
            }
        }
    }

    if (ImGui::IsKeyReleased(ImGuiKey_L))
    {
        g_suppress_ctrl_l_until_release = false;
    }
    if (ImGui::IsKeyReleased(ImGuiKey_V))
    {
        g_suppress_ctrl_v_until_release = false;
    }

    // ImGui's character queue carries actual text (including shifted symbols and
    // non-ASCII characters). Key events above carry navigation and shortcuts.
    const bool alt_gr = io.KeyCtrl && io.KeyAlt;
    if ((!io.KeyCtrl && !io.KeyAlt) || alt_gr)
    {
        const std::string typed = queued_text_as_utf8(io);
        if (!typed.empty())
        {
            cdp_client_insert_text(typed);
        }
    }
}

int mouse_button_mask(const ImGuiIO& io)
{
    int mask = 0;
    if (io.MouseDown[ImGuiMouseButton_Left]) mask |= 1;
    if (io.MouseDown[ImGuiMouseButton_Right]) mask |= 2;
    if (io.MouseDown[ImGuiMouseButton_Middle]) mask |= 4;
    return mask;
}

void dispatch_page_mouse(ImGuiIO& io, const ImVec2& image_min,
                         const ImVec2& image_size, bool image_hovered,
                         bool detect_vr_text_fields)
{
    if (!cdp_client_is_page_ready() || image_size.x <= 1.0f || image_size.y <= 1.0f)
    {
        return;
    }

    const bool captured = g_mouse_captured[0] || g_mouse_captured[1] || g_mouse_captured[2];
    const bool inside_or_captured = image_hovered || captured;
    if (!inside_or_captured)
    {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered())
        {
            g_page_input_focus.store(false);
        }
        return;
    }

    int viewport_width = 0;
    int viewport_height = 0;
    cdp_client_get_viewport_size(&viewport_width, &viewport_height);
    if (viewport_width <= 0 || viewport_height <= 0)
    {
        return;
    }

    const ImVec2 mouse = io.MousePos;
    const bool mouse_valid = ImGui::IsMousePosValid(&mouse);
    if (!mouse_valid && !captured)
    {
        return;
    }

    // VR ray pointers can briefly lose their hit while the trigger is held.
    // Keep sending the drag at the last valid page coordinate rather than
    // jumping to (0,0), which cancels Chrome's native text selection.
    double page_x = g_last_page_mouse_x;
    double page_y = g_last_page_mouse_y;
    if (mouse_valid)
    {
        const double normalized_x = std::clamp(
            (mouse.x - image_min.x) / image_size.x, 0.0f, 1.0f);
        const double normalized_y = std::clamp(
            (mouse.y - image_min.y) / image_size.y, 0.0f, 1.0f);
        page_x = normalized_x * std::max(1, viewport_width - 1);
        page_y = normalized_y * std::max(1, viewport_height - 1);
        g_last_page_mouse_x = page_x;
        g_last_page_mouse_y = page_y;
    }

    const int modifiers = current_modifiers(io);
    int buttons = mouse_button_mask(io);
    if (g_mouse_captured[0]) buttons |= 1;
    if (g_mouse_captured[1]) buttons |= 2;
    if (g_mouse_captured[2]) buttons |= 4;

    if (mouse_valid &&
        (std::fabs(mouse.x - g_last_mouse_x) >= 0.5f ||
         std::fabs(mouse.y - g_last_mouse_y) >= 0.5f))
    {
        // Supplying both the left-button field and buttons bit keeps Chromium
        // in native drag-selection mode throughout a held-trigger gesture.
        // CDP uses the buttons bitmask to represent held buttons on movement;
        // the `button` field is reserved for the button associated with an edge.
        cdp_client_dispatch_mouse_event("mouseMoved", page_x, page_y,
                                        "none", buttons, 0, modifiers);
        g_last_mouse_x = mouse.x;
        g_last_mouse_y = mouse.y;
    }

    const ImGuiMouseButton imgui_buttons[] = {
        ImGuiMouseButton_Left, ImGuiMouseButton_Right, ImGuiMouseButton_Middle
    };
    const char* cdp_buttons[] = {"left", "right", "middle"};
    const int button_masks[] = {1, 2, 4};
    for (int i = 0; i < 3; ++i)
    {
        const ImGuiMouseButton button = imgui_buttons[i];
        if (mouse_valid && ImGui::IsMouseClicked(button) && image_hovered)
        {
            g_page_input_focus.store(true);
            g_mouse_captured[i] = true;
            const int down_buttons = buttons | button_masks[i];
            const int click_count = ImGui::IsMouseDoubleClicked(button) ? 2 : 1;
            cdp_client_dispatch_mouse_event("mousePressed", page_x, page_y,
                                            cdp_buttons[i], down_buttons,
                                            click_count, modifiers);
            if (detect_vr_text_fields && button == ImGuiMouseButton_Left)
            {
                app_log("browser", "VR webpage pointer press at %.1f, %.1f", page_x, page_y);
            }
        }
        if (ImGui::IsMouseReleased(button) && g_mouse_captured[i])
        {
            const int up_buttons = buttons & ~button_masks[i];
            cdp_client_dispatch_mouse_event("mouseReleased", page_x, page_y,
                                            cdp_buttons[i], up_buttons,
                                            1, modifiers);
            g_mouse_captured[i] = false;
            if (button == ImGuiMouseButton_Left && detect_vr_text_fields)
            {
                // Query only after the full press/drag/release sequence. The
                // CDP query reads selectionStart/selectionEnd from the focused
                // input/textarea so the SteamVR editor inherits the range.
                app_log("browser", "VR webpage pointer release at %.1f, %.1f", page_x, page_y);
                queue_focused_editable_query();
            }
        }
    }

    if (mouse_valid && image_hovered && io.MouseWheel != 0.0f)
    {
        cdp_client_dispatch_mouse_event("mouseWheel", page_x, page_y,
                                        "none", buttons, 0, modifiers,
                                        0.0, -static_cast<double>(io.MouseWheel) * 120.0);
    }
}

} // namespace

void browser_view_open(void)
{
    g_browser_open.store(true);
    g_page_input_focus.store(false);
    invalidate_focused_editable_query();
    g_web_keyboard_target_active = false;
    g_web_keyboard_target_multiline = false;
    g_web_keyboard_target_password = false;
    g_keyboard_address_text_pending = false;
    g_keyboard_address_original_url.clear();
    g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
    g_address_pointer_captured = false;
    g_last_mouse_x = g_last_mouse_y = -1.0f;
    start_browser_session();
    browser_view_set_capture_visible(true);
}

void browser_view_open_url(const std::string& url)
{
    if (!is_bookmarkable_url(url))
    {
        browser_view_open();
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
        g_pending_navigation = url;
    }
    browser_view_open();
}

void browser_view_close(void)
{
    g_browser_open.store(false);
    g_page_input_focus.store(false);
    invalidate_focused_editable_query();
    g_web_keyboard_target_active = false;
    g_web_keyboard_target_multiline = false;
    g_web_keyboard_target_password = false;
    g_keyboard_address_text_pending = false;
    g_keyboard_address_original_url.clear();
    g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
    g_address_pointer_captured = false;
    g_last_mouse_x = g_last_mouse_y = -1.0f;
    {
        std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
        g_pending_navigation.clear();
    }
    browser_view_set_capture_visible(false);
}

void browser_view_set_capture_visible(bool visible)
{
    const bool previous = g_screencast_requested.exchange(visible);
    if (previous != visible)
    {
        cdp_client_set_screencast_active(visible);
    }
}

void browser_view_shutdown(void)
{
    // The app is exiting: make the panel inert before transport workers stop.
    // This runs on the UI/GL thread, so ImGui mouse state remains thread-owned.
    g_browser_open.store(false);
    g_page_input_focus.store(false);
    g_page_fullscreen.store(false);
    g_screencast_requested.store(false);
    invalidate_focused_editable_query();
    g_web_keyboard_target_active = false;
    g_web_keyboard_target_multiline = false;
    g_web_keyboard_target_password = false;
    g_keyboard_address_text_pending = false;
    g_keyboard_address_original_url.clear();
    g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
    g_suppress_ctrl_l_until_release = false;
    g_suppress_ctrl_v_until_release = false;
    {
        std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
        g_pending_navigation.clear();
    }
    steamvr_keyboard::shutdown();
    // Do not enqueue Page.stopScreencast during process teardown. The CDP
    // worker is stopped immediately after this state-only transition.
}

void browser_view_notify_chrome_closed(void)
{
    // Called by the CDP worker. Only touch atomics here; ImGui input state and
    // mouse-button bookkeeping remain owned by the UI thread.
    g_page_input_focus.store(false);
    g_browser_open.store(false);
    g_page_fullscreen.store(false);
    g_screencast_requested.store(false);
    set_local_status("Chrome window closed. The Tri_Player Browser panel was closed too.");
}

bool browser_view_is_open(void)
{
    return g_browser_open.load();
}

bool browser_view_is_page_fullscreen(void)
{
    return g_page_fullscreen.load();
}

void browser_view_set_page_fullscreen(bool fullscreen)
{
    g_page_fullscreen.store(fullscreen);
    if (fullscreen)
    {
        // Keep Escape and page keyboard input routed to Chrome while the
        // website is in fullscreen, even though the toolbar is hidden.
        g_page_input_focus.store(true);
    }
}

bool browser_view_has_input_focus(void)
{
    return g_page_input_focus.load();
}

void browser_view_set_connection_status(const char* status)
{
    set_local_status(status ? status : "");
}

void browser_view_set_current_url(const char* url)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    g_current_url = url ? url : "";
}

void browser_view_set_current_title(const char* title)
{
    std::lock_guard<std::mutex> lock(g_view_mutex);
    g_current_title = title ? one_line_title(title) : "";
}

std::vector<BrowserBookmark> browser_view_get_bookmarks(void)
{
    std::lock_guard<std::mutex> lock(g_site_bookmarks_mutex);
    load_site_bookmarks_locked();
    return g_site_bookmarks;
}

bool browser_view_is_current_url_bookmarked(void)
{
    const std::string url = current_url_copy();
    if (!is_bookmarkable_url(url))
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_site_bookmarks_mutex);
    load_site_bookmarks_locked();
    return std::any_of(g_site_bookmarks.begin(), g_site_bookmarks.end(),
        [&url](const BrowserBookmark& bookmark) { return bookmark.url == url; });
}

void browser_view_toggle_current_bookmark(void)
{
    const std::string url = current_url_copy();
    if (!is_bookmarkable_url(url))
    {
        return;
    }

    std::string title = one_line_title(current_title_copy());
    if (title.empty())
    {
        title = fallback_bookmark_title(url);
    }

    std::lock_guard<std::mutex> lock(g_site_bookmarks_mutex);
    load_site_bookmarks_locked();
    const auto found = std::find_if(g_site_bookmarks.begin(), g_site_bookmarks.end(),
        [&url](const BrowserBookmark& bookmark) { return bookmark.url == url; });
    if (found != g_site_bookmarks.end())
    {
        g_site_bookmarks.erase(found);
    }
    else
    {
        g_site_bookmarks.push_back(BrowserBookmark{title, url});
    }
    save_site_bookmarks_locked();
}

void browser_view_remove_bookmark(const std::string& url)
{
    std::lock_guard<std::mutex> lock(g_site_bookmarks_mutex);
    load_site_bookmarks_locked();
    const auto found = std::remove_if(g_site_bookmarks.begin(), g_site_bookmarks.end(),
        [&url](const BrowserBookmark& bookmark) { return bookmark.url == url; });
    if (found != g_site_bookmarks.end())
    {
        g_site_bookmarks.erase(found, g_site_bookmarks.end());
        save_site_bookmarks_locked();
    }
}

void browser_view_set_bookmark_icons(unsigned int unbookmarked_texture,
                                     unsigned int bookmarked_texture)
{
    g_bookmark_off_texture = unbookmarked_texture;
    g_bookmarked_texture = bookmarked_texture;
}

void browser_view_set_navigation_icons(unsigned int back_texture,
                                       unsigned int forward_texture,
                                       unsigned int refresh_texture)
{
    g_navigation_back_texture = back_texture;
    g_navigation_forward_texture = forward_texture;
    g_navigation_refresh_texture = refresh_texture;
}

void browser_view_sync_chrome_behind(void* host_window)
{
    // This is intentionally safe to call every desktop frame. The launcher
    // compares actual bounds and z-order, and only queues a Win32 position
    // change when the app has moved or Chrome is no longer directly behind it.
    // In immersive website fullscreen both native windows must cover the same
    // monitor rectangle (including when the app has moved to a 4K display). In
    // normal mode, leave Chrome's size to the page-viewport matcher below.
    chrome_launcher_position_behind(host_window, g_page_fullscreen.load());
}

void browser_view_draw_fullscreen(ImVec2 screen_pos, ImVec2 size)
{
    if (!g_was_drawing_fullscreen_surface)
    {
        g_last_mouse_x = -1.0f;
        g_last_mouse_y = -1.0f;
        g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
    }
    g_was_drawing_fullscreen_surface = true;

    if (!g_browser_open.load())
    {
        return;
    }

    chrome_launcher_clear_taskbar_attention();
    ImGuiIO& io = ImGui::GetIO();
    // In website fullscreen, Chrome already owns a fullscreen window. Keep its
    // own page raster, but do not show Browser chrome or resize the native window.
    update_capture_size_from_panel_size(size, false);

    ImGui::SetNextWindowPos(screen_pos);
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("BrowserFullscreenSurface", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoBackground);

    const ImVec2 content_size = ImGui::GetContentRegionAvail();
    int texture_width = 0;
    int texture_height = 0;
    const unsigned int texture = browser_capture_texture(&texture_width, &texture_height);
    if (texture != 0 && texture_width > 0 && texture_height > 0)
    {
        const ImVec2 image_min = ImGui::GetCursorScreenPos();
        ImGui::Image((ImTextureID)(intptr_t)texture, content_size,
                     ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f));
        // The immersive surface intentionally replaces all regular UI windows.
        // Hit-test the full-bleed image directly instead of depending on ImGui's
        // item/window hover order, which can be stale for the first frames after
        // the borderless fullscreen transition.
        const ImVec2 image_max(image_min.x + content_size.x, image_min.y + content_size.y);
        const bool image_hovered = io.MousePos.x >= image_min.x && io.MousePos.x < image_max.x &&
                                   io.MousePos.y >= image_min.y && io.MousePos.y < image_max.y;
        dispatch_page_mouse(io, image_min, content_size, image_hovered, false);
        if (image_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            g_page_input_focus.store(true);
        }
        draw_browser_render_diagnostics(image_min, content_size, BrowserRenderSurface::DesktopFullscreen);
    }
    else
    {
        // Keep a black, full-bleed surface while Chrome's next fullscreen frame arrives.
        ImGui::InvisibleButton("##BrowserFullscreenWaiting", content_size);
    }

    if (g_page_input_focus.load())
    {
        dispatch_page_keyboard(io);
    }

    ImGui::End();
    ImGui::PopStyleVar(3);
}

void browser_view_draw(ImVec2 size, BrowserRenderSurface surface)
{
    if (g_was_drawing_fullscreen_surface)
    {
        g_last_mouse_x = -1.0f;
        g_last_mouse_y = -1.0f;
        g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
        g_last_mouse_x = g_last_mouse_y = -1.0f;
        g_was_drawing_fullscreen_surface = false;
    }

    if (!g_browser_open.load())
    {
        return;
    }

    chrome_launcher_clear_taskbar_attention();
    ImGuiIO& io = ImGui::GetIO();

    // Consume focus queries that were queued after a VR page click. The CDP
    // callback only publishes data; all ImGui and keyboard state stays here.
    process_focused_editable_query(surface);

    // The SteamVR keyboard lives in a companion OpenVR process. Poll its result
    // here so the returned text is applied on the ImGui/UI thread.
    bool keyboard_result_received = false;
    bool keyboard_submitted_text = false;
    std::string keyboard_live_text;
    std::uint32_t keyboard_live_caret_utf8 = 0;
    if (steamvr_keyboard::take_update(keyboard_live_text, &keyboard_live_caret_utf8))
    {
        if (g_web_keyboard_target_active)
        {
            cdp_client_update_focused_editable(
                keyboard_live_text, keyboard_live_caret_utf8, false);
            g_page_input_focus.store(false);
        }
        else
        {
            // Once the first address character arrives, hold the address
            // buffer instead of resyncing it from Chrome's current URL.
            if (!g_keyboard_address_text_pending)
            {
                g_keyboard_address_original_url = current_url_copy();
                g_keyboard_address_text_pending = true;
            }
            strncpy_s(g_address_buffer, sizeof(g_address_buffer), keyboard_live_text.c_str(), _TRUNCATE);
            g_address_initialized = true;
            g_address_keyboard_selection_active = false;
            g_address_input_buffer_needs_reload = true;
            g_page_input_focus.store(false);
        }
    }

    std::string keyboard_text;
    std::uint32_t keyboard_result_caret_utf8 = 0;
    if (steamvr_keyboard::take_result(keyboard_text, &keyboard_result_caret_utf8))
    {
        keyboard_result_received = true;
        g_page_input_focus.store(false);
        if (g_web_keyboard_target_active)
        {
            cdp_client_update_focused_editable(
                keyboard_text, keyboard_result_caret_utf8, true);
            if (!g_web_keyboard_target_multiline)
            {
                cdp_client_press_enter_on_focused_editable();
            }
            set_local_status(g_web_keyboard_target_password
                ? "Password field input completed."
                : "Webpage text input completed.");
            g_web_keyboard_target_active = false;
            g_web_keyboard_target_multiline = false;
            g_web_keyboard_target_password = false;
        }
        else
        {
            // The external keyboard is finished. Release the still-active ImGui
            // input only now; while it is open, retaining the active widget keeps
            // its drag-highlight visible after trigger release.
            g_address_keyboard_selection_active = false;
            ImGui::ClearActiveID();
            // Address-bar result: preserve the existing navigation behavior.
            if (keyboard_text.empty())
            {
                g_keyboard_address_text_pending = false;
                g_keyboard_address_original_url.clear();
                const std::string current = current_url_copy();
                strncpy_s(g_address_buffer, sizeof(g_address_buffer), current.c_str(), _TRUNCATE);
                set_local_status("SteamVR keyboard closed without an address.");
            }
            else
            {
                g_keyboard_address_original_url = current_url_copy();
                g_keyboard_address_text_pending = true;
                strncpy_s(g_address_buffer, sizeof(g_address_buffer), keyboard_text.c_str(), _TRUNCATE);
                keyboard_submitted_text = true;
                set_local_status("SteamVR keyboard text received. Sending it to the browser...");
            }
        }
        g_address_initialized = true;
    }
    std::string keyboard_error;
    if (steamvr_keyboard::take_error(keyboard_error))
    {
        g_address_keyboard_selection_active = false;
        g_web_keyboard_target_active = false;
        g_web_keyboard_target_multiline = false;
        g_web_keyboard_target_password = false;
        set_local_status(keyboard_error);
    }
    std::string keyboard_warning;
    if (steamvr_keyboard::take_warning(keyboard_warning))
    {
        // A grab-bar visibility warning must not cancel the active webpage
        // field target; keyboard text still needs to flow into that element.
        set_local_status(keyboard_warning);
    }

    if (ImGui::IsKeyReleased(ImGuiKey_L))
    {
        g_suppress_ctrl_l_until_release = false;
    }
    if (ImGui::IsKeyReleased(ImGuiKey_V))
    {
        g_suppress_ctrl_v_until_release = false;
    }

    // Ctrl+L is a Browser-panel shortcut even before the page itself has focus.
    const bool address_shortcut = io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_L, false);
    if (address_shortcut)
    {
        g_page_input_focus.store(false);
        g_suppress_ctrl_l_until_release = true;
    }

    const float frame_height = ImGui::GetFrameHeight();
    const float close_width = std::max(62.0f, frame_height * 2.1f);
    const bool chrome_running = chrome_launcher_is_running();
    const bool page_ready = cdp_client_is_page_ready();

    if (page_ready)
    {
        std::string pending_url;
        {
            std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
            pending_url.swap(g_pending_navigation);
        }
        if (!pending_url.empty() && !cdp_client_navigate(pending_url))
        {
            std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
            if (g_pending_navigation.empty())
            {
                g_pending_navigation = std::move(pending_url);
            }
        }
    }

    const std::string current_url = current_url_copy();
    if (g_keyboard_address_text_pending &&
        current_url != g_keyboard_address_original_url)
    {
        // Chrome has now published the new page URL; normal address-bar syncing
        // can resume without losing the keyboard's committed text prematurely.
        g_keyboard_address_text_pending = false;
        g_keyboard_address_original_url.clear();
    }

    const bool address_focus_request = address_shortcut;
    if (!g_address_initialized || (!ImGui::IsAnyItemActive() &&
        !address_focus_request && !keyboard_result_received &&
        !g_keyboard_address_text_pending))
    {
        strncpy_s(g_address_buffer, sizeof(g_address_buffer), current_url.c_str(), _TRUNCATE);
        g_address_initialized = true;
    }

    // Give the toolbar child matching top/bottom padding so the navigation icons,
    // address field, bookmark and Close control sit vertically centered in its row.
    // The parent uses different WindowPadding values on desktop and in VR, so
    // derive the child height from the active style instead of hard-coding it.
    const float toolbar_vertical_padding = std::max(0.0f, ImGui::GetStyle().WindowPadding.y);
    const float toolbar_height = frame_height + toolbar_vertical_padding * 2.0f;
    ImGui::BeginChild("BrowserToolbar", ImVec2(0.0f, toolbar_height),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    auto draw_navigation_button = [&](const char* id, unsigned int texture,
                                      const char* fallback, const char* tooltip) -> bool
    {
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(frame_height, frame_height));
        const ImVec2 button_min = ImGui::GetItemRectMin();
        const ImVec2 button_max = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        // Keep the navigation hit target, but leave its background fully
        // transparent so only the supplied PNG icon is visible.

        if (texture != 0)
        {
            const float inset = frame_height * 0.10f;
            draw->AddImage((ImTextureID)(intptr_t)texture,
                ImVec2(button_min.x + inset, button_min.y + inset),
                ImVec2(button_max.x - inset, button_max.y - inset));
        }
        else
        {
            const ImVec2 text_size = ImGui::CalcTextSize(fallback);
            draw->AddText(ImVec2(button_min.x + (frame_height - text_size.x) * 0.5f,
                                 button_min.y + (frame_height - text_size.y) * 0.5f),
                          IM_COL32(35, 42, 52, 255), fallback);
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", tooltip);
        }
        return clicked;
    };

    ImGui::BeginDisabled(!page_ready);
    const bool back_clicked = draw_navigation_button("##BrowserBack", g_navigation_back_texture,
                                                      "<", "Back");
    ImGui::SameLine();
    const bool forward_clicked = draw_navigation_button("##BrowserForward", g_navigation_forward_texture,
                                                         ">", "Forward");
    ImGui::SameLine();
    const bool reload_clicked = draw_navigation_button("##BrowserRefresh", g_navigation_refresh_texture,
                                                        "R", "Refresh");
    ImGui::EndDisabled();
    if (back_clicked) cdp_client_go_back();
    if (forward_clicked) cdp_client_go_forward();
    if (reload_clicked) cdp_client_reload();
    ImGui::SameLine();

    const float item_spacing = ImGui::GetStyle().ItemSpacing.x;
    const float bp_indicator_width = ImGui::CalcTextSize("BP: Port unavailable").x + item_spacing;
    const float bookmark_button_width = frame_height + item_spacing;
    // VR already has a single Close control in the Browser panel header. Keep the
    // toolbar Close button on desktop only, and let the address field reclaim its space.
    const float toolbar_close_width = surface == BrowserRenderSurface::VR ? 0.0f : close_width;
    const float reserved_width = toolbar_close_width + bp_indicator_width +
        (cdp_client_is_loading() ? 74.0f + item_spacing : 0.0f) +
        bookmark_button_width + item_spacing;
    const float address_width = std::max(80.0f,
        ImGui::GetContentRegionAvail().x - reserved_width);
    ImGui::SetNextItemWidth(address_width);
    if (address_focus_request)
    {
        ImGui::SetKeyboardFocusHere();
    }
    const ImGuiID address_id = ImGui::GetID("##BrowserAddress");
    if (g_address_keyboard_selection_active)
    {
        // Reassert the address widget as ImGui's active input while the
        // companion overlay is open. This keeps ImGui's retained selection
        // range rendered instead of dimming/collapsing it on trigger release.
        if (ImGui::GetInputTextState(address_id) != nullptr)
        {
            ImGui::SetActiveID(address_id, ImGui::GetCurrentWindow());
            ImGui::SetFocusID(address_id, ImGui::GetCurrentWindow());
        }
        else
        {
            g_address_keyboard_selection_active = false;
        }
    }
    if (g_address_input_buffer_needs_reload)
    {
        if (ImGuiInputTextState* input_state = ImGui::GetInputTextState(address_id))
        {
            // The helper has already applied any selected-range replacement.
            // Move the native caret to the end of the updated address and stop
            // showing the previous selection only after the user edits text.
            input_state->ReloadUserBufAndMoveToEnd();
        }
        g_address_input_buffer_needs_reload = false;
    }
    const ImGuiInputTextFlags address_flags = ImGuiInputTextFlags_EnterReturnsTrue |
        (address_focus_request ? ImGuiInputTextFlags_AutoSelectAll : ImGuiInputTextFlags_None);
    const bool address_edited_navigate = ImGui::InputText("##BrowserAddress", g_address_buffer,
        sizeof(g_address_buffer), address_flags);
    const bool address_active = ImGui::IsItemActive();
    const bool address_hovered = ImGui::IsItemHovered();
    if (surface == BrowserRenderSurface::VR &&
        address_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        g_address_pointer_captured = true;
    }
    const bool address_pointer_released = surface == BrowserRenderSurface::VR &&
        g_address_pointer_captured && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    if (address_pointer_released)
    {
        g_address_pointer_captured = false;
    }

    if (address_active)
    {
        g_page_input_focus.store(false);
        g_web_keyboard_target_active = false;
        g_web_keyboard_target_multiline = false;
        g_web_keyboard_target_password = false;
        invalidate_focused_editable_query();
    }
    if (address_pointer_released)
    {
        // GetInputTextState exposes the native selection created by ImGui while
        // the trigger was held. Pass its UTF-8 byte range to the companion
        // keyboard so Backspace removes the highlighted section and typing
        // replaces it. A normal click produces a collapsed caret range.
        std::uint32_t selection_start = static_cast<std::uint32_t>(std::strlen(g_address_buffer));
        std::uint32_t selection_end = selection_start;
        const ImGuiID address_id = ImGui::GetID("##BrowserAddress");
        if (ImGuiInputTextState* input_state = ImGui::GetInputTextState(address_id))
        {
            const int state_start = std::max(0, input_state->GetSelectionStart());
            const int state_end = std::max(0, input_state->GetSelectionEnd());
            const std::uint32_t text_bytes = static_cast<std::uint32_t>(std::strlen(g_address_buffer));
            selection_start = std::min<std::uint32_t>(
                utf8_byte_offset_from_imgui_index(g_address_buffer, state_start), text_bytes);
            selection_end = std::min<std::uint32_t>(
                utf8_byte_offset_from_imgui_index(g_address_buffer, state_end), text_bytes);
            if (selection_start > selection_end)
            {
                std::swap(selection_start, selection_end);
            }
        }

        app_log("browser", "VR address field trigger released: selection [%u, %u] of %zu UTF-8 bytes",
                selection_start, selection_end, std::strlen(g_address_buffer));

        steamvr_keyboard::KeyboardAnchor keyboard_anchor{};
        const bool have_browser_pose =
            vr_session_get_panel_pose(keyboard_anchor.panel_position,
                                      keyboard_anchor.panel_orientation_xyzw) &&
            vr_session_get_head_pose(keyboard_anchor.head_position,
                                     keyboard_anchor.head_orientation_xyzw);
        if (steamvr_keyboard::request(std::string(g_address_buffer),
                                      have_browser_pose ? &keyboard_anchor : nullptr,
                                      false, false, selection_start, selection_end))
        {
            g_address_keyboard_selection_active = selection_start < selection_end;
            // Keep the ImGui InputText active while the external keyboard is
            // open. Its native text selection remains visible until live text
            // arrives, at which point the state is reloaded from the helper.
            set_local_status(have_browser_pose
                ? "Opening the SteamVR keyboard beside the Browser panel..."
                : "Opening the SteamVR keyboard (Browser pose unavailable)...");
        }
        else
        {
            set_local_status("The SteamVR keyboard request could not be queued.");
        }
    }
    const bool navigate = address_edited_navigate || keyboard_submitted_text;
    if (navigate)
    {
        const std::string destination = normalize_navigation_text(g_address_buffer);
        if (!destination.empty())
        {
            if (cdp_client_navigate(destination))
            {
                strncpy_s(g_address_buffer, sizeof(g_address_buffer), destination.c_str(), _TRUNCATE);
                g_page_input_focus.store(false);
            }
            else if (keyboard_submitted_text)
            {
                // Keep the received value in the field so the user can retry
                // once Chrome's DevTools page is ready instead of losing it.
                set_local_status("Keyboard text received, but the browser is not ready. Press Enter to retry.");
            }
        }
    }
    ImGui::SameLine();
    const bool current_page_bookmarked = browser_view_is_current_url_bookmarked();
    const unsigned int bookmark_texture = current_page_bookmarked
        ? g_bookmarked_texture : g_bookmark_off_texture;
    const bool bookmark_button_clicked = ImGui::InvisibleButton(
        "##BrowserSiteBookmark", ImVec2(frame_height, frame_height));
    const ImVec2 bookmark_min = ImGui::GetItemRectMin();
    const ImVec2 bookmark_max = ImGui::GetItemRectMax();
    const ImU32 bookmark_bg = ImGui::IsItemActive() ? IM_COL32(55, 83, 112, 240) :
        (ImGui::IsItemHovered() ? IM_COL32(42, 56, 73, 240) : IM_COL32(26, 34, 45, 220));
    ImGui::GetWindowDrawList()->AddRectFilled(bookmark_min, bookmark_max, bookmark_bg, 5.0f);
    if (bookmark_texture != 0)
    {
        const float inset = frame_height * 0.17f;
        ImGui::GetWindowDrawList()->AddImage((ImTextureID)(intptr_t)bookmark_texture,
            ImVec2(bookmark_min.x + inset, bookmark_min.y + inset),
            ImVec2(bookmark_max.x - inset, bookmark_max.y - inset));
    }
    else
    {
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(bookmark_min.x + frame_height * 0.28f, bookmark_min.y + frame_height * 0.06f),
            ImGui::GetColorU32(ImGuiCol_Text), current_page_bookmarked ? "★" : "☆");
    }
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip(current_page_bookmarked ? "Remove website from saved sites" :
                          "Save this website to Main Menu");
    }
    if (bookmark_button_clicked)
    {
        browser_view_toggle_current_bookmark();
    }
    ImGui::SameLine();
    if (cdp_client_is_loading())
    {
        ImGui::TextDisabled("Loading...");
        ImGui::SameLine();
    }
    const buttplug_server::State bp_state = buttplug_server::get_state();
    if (bp_state == buttplug_server::State::Connected)
    {
        ImGui::TextColored(ImVec4(0.35f, 0.82f, 0.55f, 1.0f), "BP: Connected");
    }
    else if (bp_state == buttplug_server::State::Listening)
    {
        ImGui::TextDisabled("BP: Listening");
    }
    else if (bp_state == buttplug_server::State::Error)
    {
        ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.32f, 1.0f), "BP: Port unavailable");
    }
    else
    {
        ImGui::TextDisabled("BP: Offline");
    }
    if (surface != BrowserRenderSurface::VR)
    {
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(close_width, frame_height)))
        {
            browser_view_close();
        }
    }
    ImGui::EndChild();

    if (!g_browser_open.load())
    {
        return;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("BrowserContent", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 content_size = ImGui::GetContentRegionAvail();
    update_capture_size_from_panel_size(content_size);
    const std::string status = connection_status_copy();
    const std::string profile = wide_to_utf8(chrome_launcher_get_profile_directory());
    const bool connected = cdp_client_is_connected();

    int texture_width = 0;
    int texture_height = 0;
    const unsigned int texture = browser_capture_texture(&texture_width, &texture_height);
    if (texture != 0 && texture_width > 0 && texture_height > 0)
    {
        const ImVec2 image_min = ImGui::GetCursorScreenPos();
        const ImVec2 image_size = ImGui::GetContentRegionAvail();
        ImGui::Image((ImTextureID)(intptr_t)texture, image_size,
                     ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f));
        const bool image_hovered = ImGui::IsItemHovered();
        dispatch_page_mouse(io, image_min, image_size, image_hovered,
                            surface == BrowserRenderSurface::VR);
        if (image_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            g_page_input_focus.store(true);
        }
        draw_browser_render_diagnostics(image_min, image_size, surface);
    }
    else
    {
        draw_browser_render_diagnostics(ImGui::GetCursorScreenPos(), content_size, surface);
        const char* heading = page_ready ? "WAITING FOR FIRST PAGE FRAME" :
                              (connected ? "ATTACHING TO PAGE" : "BROWSER SETUP");
        const ImVec2 heading_size = ImGui::CalcTextSize(heading);
        const float top = std::max(18.0f, (content_size.y - 210.0f) * 0.5f);
        ImGui::SetCursorPos(ImVec2(std::max(16.0f, (content_size.x - heading_size.x) * 0.5f), top));
        if (page_ready)
        {
            ImGui::TextColored(ImVec4(0.35f, 0.82f, 0.55f, 1.0f), "%s", heading);
        }
        else
        {
            ImGui::TextDisabled("%s", heading);
        }

        const float message_width = std::max(120.0f, std::min(660.0f, content_size.x - 48.0f));
        ImGui::SetCursorPosX(std::max(16.0f, (content_size.x - message_width) * 0.5f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + message_width);
        ImGui::TextWrapped("%s", status.c_str());
        ImGui::PopTextWrapPos();

        ImGui::SetCursorPosX(std::max(16.0f, (content_size.x - message_width) * 0.5f));
        if (chrome_running)
        {
            if (!cdp_client_is_running() && !page_ready && ImGui::Button("Reconnect", ImVec2(110.0f, 0.0f)))
            {
                start_browser_session();
            }
        }
        else
        {
            if (ImGui::Button("Choose Chrome Executable...", ImVec2(230.0f, 0.0f)))
            {
                if (chrome_launcher_browse_for_path())
                {
                    set_local_status("Chrome path selected. Launching the dedicated browser profile...");
                    start_browser_session();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Retry", ImVec2(80.0f, 0.0f)))
            {
                start_browser_session();
            }
        }

        ImGui::SetCursorPosX(std::max(16.0f, (content_size.x - message_width) * 0.5f));
        ImGui::TextDisabled("The Chrome page will appear here while the Browser panel is open.");
        ImGui::SetCursorPosX(std::max(16.0f, (content_size.x - message_width) * 0.5f));
        ImGui::TextDisabled("Install your adblock extension in this dedicated profile once; Tri_Player will reuse it.");
        ImGui::SetCursorPosX(std::max(16.0f, (content_size.x - message_width) * 0.5f));
        ImGui::TextDisabled("Profile: %s", profile.c_str());
    }

    if (g_page_input_focus.load() && !address_active)
    {
        dispatch_page_keyboard(io);
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
    (void)size;
}
