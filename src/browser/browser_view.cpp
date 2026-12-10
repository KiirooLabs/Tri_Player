/*
 * Tri_Player - Embedded browser user interface.
 *
 * Draws and manages the Browser panel, including navigation, address entry,
 * page input, bookmarks, fullscreen behavior, and desktop/VR presentation.
 * Connects the UI to Chrome, CDP, frame capture, and the in-app VR keyboard.
 *
 * Notes:
 * - This is the browser UI/coordinator; Chrome process management, CDP
 *   transport, and frame capture are implemented in separate files.
 * - Keep background-thread results synchronized before using them in the UI.
 * - On the VR surface, browser toolbar text, button hit areas, spacing, and padding follow
 *   the logical panel scale so the controls remain proportionate as the panel grows.
 * - Toolbar scaling is presentation-only and does not increase the OpenXR framebuffer resolution.
 */
#include "browser/browser_view.h"
#include "browser/vr_keyboard_layout.h"

#include "browser/chrome_launcher.h"
#include "browser/cdp_client.h"
#include "browser/browser_capture.h"
#include "net/buttplug_server.h"
#include "core/log.h"
#include "imgui_internal.h"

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
    bool g_vr_capture_window_resize_active = false;
    std::atomic<std::uint64_t> g_focused_editable_query_sequence{0};
    std::mutex g_focused_editable_query_mutex;

    bool g_focused_editable_query_ready = false;

    CdpFocusedEditableField g_focused_editable_query_result;

    std::string g_connection_status = "Chrome has not been started yet.";
    std::string g_current_url = "about:blank";
    std::string g_current_title;

    std::string current_url_copy(void);

    char g_address_buffer[2048] = "about:blank";
    bool g_address_initialized = false;
    bool g_keyboard_address_submit_pending = false;
    bool g_keyboard_address_navigation_pending = false;
    bool g_vr_keyboard_address_editing = false;
    std::string g_keyboard_address_original_url;
    bool g_suppress_ctrl_l_until_release = false;
    bool g_suppress_ctrl_v_until_release = false;
    bool g_mouse_captured[3] = {false, false, false};

    bool g_address_pointer_captured = false;
    bool g_vr_keyboard_active = false;
    bool g_vr_keyboard_address_target = false;
    bool g_vr_keyboard_multiline = false;
    bool g_vr_keyboard_password = false;
    bool g_vr_keyboard_shift = false;
    bool g_vr_keyboard_symbols = false;
    std::string g_vr_keyboard_text;
    size_t g_vr_keyboard_caret = 0;
    size_t g_vr_keyboard_selection_start = 0;
    size_t g_vr_keyboard_selection_end = 0;
    float g_vr_keyboard_backspace_hold_seconds = 0.0f;
    float g_vr_keyboard_backspace_repeat_seconds = 0.0f;

    float g_last_mouse_x = -1.0f;
    float g_last_mouse_y = -1.0f;

    double g_last_page_mouse_x = 0.0;
    double g_last_page_mouse_y = 0.0;

    bool g_was_drawing_fullscreen_surface = false;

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

    size_t utf8_boundary_before(const std::string& text, size_t offset)
    {

        offset = std::min(offset, text.size());
        while (offset > 0 && offset < text.size() &&
               (static_cast<unsigned char>(text[offset]) & 0xc0u) == 0x80u)
            --offset;
        return offset;
    }

    void begin_vr_keyboard(bool address_target, const std::string& initial_text,
                           bool multiline, bool password, uint32_t selection_start,
                           uint32_t selection_end)
    {

        g_vr_keyboard_backspace_hold_seconds = 0.0f;
        g_vr_keyboard_backspace_repeat_seconds = 0.0f;
        g_vr_keyboard_active = true;
        g_vr_keyboard_address_target = address_target;
        g_vr_keyboard_multiline = multiline;
        g_vr_keyboard_password = password;
        g_vr_keyboard_shift = false;
        g_vr_keyboard_symbols = false;
        g_vr_keyboard_text = password ? std::string{} : initial_text.substr(0, 4096);
        g_vr_keyboard_selection_start = utf8_boundary_before(
            g_vr_keyboard_text, password ? 0u : selection_start);
        g_vr_keyboard_selection_end = utf8_boundary_before(
            g_vr_keyboard_text, password ? 0u : selection_end);
        if (g_vr_keyboard_selection_start > g_vr_keyboard_selection_end)
            std::swap(g_vr_keyboard_selection_start, g_vr_keyboard_selection_end);
        g_vr_keyboard_caret = g_vr_keyboard_selection_end;
        g_vr_keyboard_address_editing = address_target;
        g_page_input_focus.store(false);
        if (!address_target)
            cdp_client_restore_focused_editable_selection();
    }

    void publish_vr_keyboard_live_text(void)
    {

        if (!g_vr_keyboard_active)
            return;

        if (g_vr_keyboard_address_target)
        {

            strncpy_s(g_address_buffer, sizeof(g_address_buffer),
                      g_vr_keyboard_text.c_str(), _TRUNCATE);
            g_address_initialized = true;
            g_vr_keyboard_address_editing = true;
        }
        else
        {

            cdp_client_update_focused_editable(
                g_vr_keyboard_text, static_cast<uint32_t>(g_vr_keyboard_caret), false);
        }
    }

    void insert_vr_keyboard_text(const std::string& value)
    {

        if (value.empty())
            return;

        const size_t start = std::min(g_vr_keyboard_selection_start, g_vr_keyboard_text.size());
        const size_t end = std::min(g_vr_keyboard_selection_end, g_vr_keyboard_text.size());
        const size_t retained_size = g_vr_keyboard_text.size() - (end - start);
        if (retained_size + value.size() > 4096)
            return;

        g_vr_keyboard_text.replace(start, end - start, value);
        g_vr_keyboard_caret = start + value.size();
        g_vr_keyboard_selection_start = g_vr_keyboard_caret;
        g_vr_keyboard_selection_end = g_vr_keyboard_caret;
        g_vr_keyboard_shift = false;
        publish_vr_keyboard_live_text();
    }

    void backspace_vr_keyboard_text(void)
    {

        const std::string previous_text = g_vr_keyboard_text;
        if (g_vr_keyboard_selection_start != g_vr_keyboard_selection_end)
        {

            const size_t start = std::min(g_vr_keyboard_selection_start, g_vr_keyboard_text.size());
            const size_t end = std::min(g_vr_keyboard_selection_end, g_vr_keyboard_text.size());
            g_vr_keyboard_text.erase(start, end - start);
            g_vr_keyboard_caret = start;
        }
        else if (g_vr_keyboard_caret > 0)
        {

            size_t start = g_vr_keyboard_caret - 1;
            while (start > 0 &&
                   (static_cast<unsigned char>(g_vr_keyboard_text[start]) & 0xc0u) == 0x80u)
                --start;
            g_vr_keyboard_text.erase(start, g_vr_keyboard_caret - start);
            g_vr_keyboard_caret = start;
        }

        g_vr_keyboard_selection_start = g_vr_keyboard_caret;
        g_vr_keyboard_selection_end = g_vr_keyboard_caret;
        if (g_vr_keyboard_text != previous_text)
            publish_vr_keyboard_live_text();
    }

    void finish_vr_keyboard(bool submit)
    {

        if (!g_vr_keyboard_active)
            return;

        if (submit && g_vr_keyboard_address_target)
        {

            strncpy_s(g_address_buffer, sizeof(g_address_buffer),
                      g_vr_keyboard_text.c_str(), _TRUNCATE);
            g_address_initialized = true;
            g_keyboard_address_submit_pending = true;
            g_keyboard_address_navigation_pending = true;
            g_keyboard_address_original_url = current_url_copy();
            set_local_status("VR keyboard text received. Sending it to the browser...");
        }
        else if (submit && !g_vr_keyboard_address_target)
        {

            cdp_client_update_focused_editable(
                g_vr_keyboard_text, static_cast<uint32_t>(g_vr_keyboard_caret), true);
            if (!g_vr_keyboard_multiline)
                cdp_client_press_enter_on_focused_editable();
            set_local_status(g_vr_keyboard_password
                ? "Password field input completed."
                : "Webpage text input completed.");
        }
        else
        {

            if (!g_vr_keyboard_address_target)
                cdp_client_release_focused_editable_selection();
            set_local_status("VR keyboard cancelled.");
        }

        g_vr_keyboard_active = false;
        g_vr_keyboard_backspace_hold_seconds = 0.0f;
        g_vr_keyboard_backspace_repeat_seconds = 0.0f;
        g_vr_keyboard_address_target = false;
        g_vr_keyboard_address_editing = false;
        g_vr_keyboard_multiline = false;
        g_vr_keyboard_password = false;
        g_vr_keyboard_shift = false;
        g_vr_keyboard_symbols = false;
        g_vr_keyboard_text.clear();
        g_vr_keyboard_caret = 0;
        g_vr_keyboard_selection_start = 0;
        g_vr_keyboard_selection_end = 0;
        g_page_input_focus.store(false);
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
                return;

            field = std::move(g_focused_editable_query_result);
            g_focused_editable_query_result = {};
            g_focused_editable_query_ready = false;
        }

        if (!field.editable)
        {

            app_log("browser", "VR pointer release did not leave a supported input/textarea focused");
            return;
        }

        if (field.value.size() > 4096)
        {

            set_local_status("This webpage field is too long for the VR keyboard (maximum 4096 bytes).");
            return;
        }

        app_log("browser", "VR editable field selected: %zu bytes, selection [%u, %u], %s%s",
                field.value.size(), field.selection_start, field.selection_end,
                field.password ? "password" : "text",
                field.multiline ? ", multiline" : "");

        begin_vr_keyboard(false, field.value, field.multiline, field.password,
                          field.selection_start, field.selection_end);
        set_local_status(field.password
            ? "VR keyboard ready for a password field."
            : (field.multiline
                ? "VR keyboard ready for a multiline webpage field."
                : "VR keyboard ready for a webpage text field."));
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

    void update_capture_size_from_panel_size(const ImVec2& available_size, bool resize_chrome_window = true,
                                             bool allow_offscreen_resize = false)
    {

        const ImGuiIO& io = ImGui::GetIO();
        const float framebuffer_scale_x = std::max(0.1f, io.DisplayFramebufferScale.x);
        const float framebuffer_scale_y = std::max(0.1f, io.DisplayFramebufferScale.y);
        const int maximum_capture_dimension = allow_offscreen_resize ? 8192 : 4096;
        const int width = std::clamp(static_cast<int>(std::lround(available_size.x * framebuffer_scale_x)),
                                     320, maximum_capture_dimension);
        const int height = std::clamp(static_cast<int>(std::lround(available_size.y * framebuffer_scale_y)),
                                      240, maximum_capture_dimension);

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

        if (resize_chrome_window)
        {

            if (!cdp_client_is_viewport_matched(width, height) &&
                (last_viewport_request.time_since_epoch().count() == 0 ||
                now - last_viewport_request >= std::chrono::milliseconds(600)))
            {

                if (cdp_client_match_viewport_to_size(width, height, allow_offscreen_resize))
                {

                    last_viewport_request = now;
                }
                else
                {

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

    void dispatch_page_mouse(ImGuiIO& io, const ImVec2& image_min,
                            const ImVec2& image_size, bool image_hovered,
                            bool detect_vr_text_fields)
    {

        if (!cdp_client_is_page_ready())
        {

            g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
            return;
        }

        if (image_size.x <= 1.0f || image_size.y <= 1.0f)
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
        int buttons = 0;

        if (g_mouse_captured[0]) buttons |= 1;
        if (g_mouse_captured[1]) buttons |= 2;
        if (g_mouse_captured[2]) buttons |= 4;

        if (mouse_valid &&
            (std::fabs(mouse.x - g_last_mouse_x) >= 0.5f ||
             std::fabs(mouse.y - g_last_mouse_y) >= 0.5f))
        {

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

                const int down_buttons = buttons | button_masks[i];
                const int click_count = ImGui::IsMouseDoubleClicked(button) ? 2 : 1;
                const bool queued = cdp_client_dispatch_mouse_event(
                    "mousePressed", page_x, page_y, cdp_buttons[i], down_buttons,
                    click_count, modifiers);

                if (queued)
                {

                    g_page_input_focus.store(true);
                    g_mouse_captured[i] = true;
                    buttons = down_buttons;
                }
                else if (detect_vr_text_fields)
                {

                    app_log("browser", "VR webpage pointer press could not be queued at %.1f, %.1f",
                            page_x, page_y);
                }

                if (detect_vr_text_fields && button == ImGuiMouseButton_Left && queued)
                {

                    app_log("browser", "VR webpage pointer press queued at %.1f, %.1f",
                            page_x, page_y);
                }
            }

            if (ImGui::IsMouseReleased(button) && g_mouse_captured[i])
            {

                const int up_buttons = buttons & ~button_masks[i];
                const bool queued = cdp_client_dispatch_mouse_event(
                    "mouseReleased", page_x, page_y, cdp_buttons[i], up_buttons,
                    1, modifiers);
                g_mouse_captured[i] = false;
                buttons = up_buttons;

                if (!queued && detect_vr_text_fields)
                {

                    app_log("browser", "VR webpage pointer release could not be queued at %.1f, %.1f",
                            page_x, page_y);
                }

                if (button == ImGuiMouseButton_Left && detect_vr_text_fields)
                {

                    app_log("browser", "VR webpage pointer release %s at %.1f, %.1f",
                            queued ? "queued" : "not queued", page_x, page_y);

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

    void release_captured_page_mouse_buttons(void)
    {

        if (!cdp_client_is_page_ready())
        {

            g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
            return;
        }

        const char* cdp_buttons[] = {"left", "right", "middle"};
        const int button_masks[] = {1, 2, 4};
        int buttons = 0;

        for (int i = 0; i < 3; ++i)
        {

            if (g_mouse_captured[i]) buttons |= button_masks[i];
        }

        for (int i = 0; i < 3; ++i)
        {

            if (!g_mouse_captured[i])
            {

                continue;
            }

            buttons &= ~button_masks[i];
            cdp_client_dispatch_mouse_event("mouseReleased",
                                            g_last_page_mouse_x, g_last_page_mouse_y,
                                            cdp_buttons[i], buttons, 1, 0);
            g_mouse_captured[i] = false;
        }

        g_last_mouse_x = -1.0f;
        g_last_mouse_y = -1.0f;
    }
}

void browser_view_open(void)
{

    g_browser_open.store(true);
    g_page_input_focus.store(false);

    invalidate_focused_editable_query();
    
    g_keyboard_address_submit_pending = false;
    g_keyboard_address_navigation_pending = false;
    g_vr_keyboard_address_editing = false;
    g_keyboard_address_original_url.clear();
    g_vr_keyboard_active = false;
    g_vr_keyboard_address_target = false;
    g_vr_keyboard_multiline = false;
    g_vr_keyboard_password = false;
    g_vr_keyboard_shift = false;
    g_vr_keyboard_symbols = false;
    g_vr_keyboard_text.clear();
    g_vr_keyboard_caret = 0;
    g_vr_keyboard_selection_start = 0;
    g_vr_keyboard_selection_end = 0;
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

    release_captured_page_mouse_buttons();
    cdp_client_release_focused_editable_selection();
    g_browser_open.store(false);
    g_page_input_focus.store(false);

    invalidate_focused_editable_query();

    g_keyboard_address_submit_pending = false;
    g_keyboard_address_navigation_pending = false;
    g_vr_keyboard_address_editing = false;
    g_keyboard_address_original_url.clear();
    g_vr_keyboard_active = false;
    g_vr_keyboard_address_target = false;
    g_vr_keyboard_multiline = false;
    g_vr_keyboard_password = false;
    g_vr_keyboard_shift = false;
    g_vr_keyboard_symbols = false;
    g_vr_keyboard_text.clear();
    g_vr_keyboard_caret = 0;
    g_vr_keyboard_selection_start = 0;
    g_vr_keyboard_selection_end = 0;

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

    if (previous && !visible)
    {

        release_captured_page_mouse_buttons();
    }

    if (previous != visible)
    {

        cdp_client_set_screencast_active(visible);
    }
}

void browser_view_shutdown(void)
{

    g_browser_open.store(false);
    g_page_input_focus.store(false);
    g_page_fullscreen.store(false);
    g_screencast_requested.store(false);

    invalidate_focused_editable_query();

    g_keyboard_address_submit_pending = false;
    g_keyboard_address_navigation_pending = false;
    g_vr_keyboard_address_editing = false;
    g_keyboard_address_original_url.clear();
    g_vr_keyboard_active = false;
    g_vr_keyboard_address_target = false;
    g_vr_keyboard_multiline = false;
    g_vr_keyboard_password = false;
    g_vr_keyboard_shift = false;
    g_vr_keyboard_symbols = false;
    g_vr_keyboard_text.clear();
    g_vr_keyboard_caret = 0;
    g_vr_keyboard_selection_start = 0;
    g_vr_keyboard_selection_end = 0;

    g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;

    g_suppress_ctrl_l_until_release = false;
    g_suppress_ctrl_v_until_release = false;
    {

        std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
        g_pending_navigation.clear();
    }

}

void browser_view_notify_chrome_closed(void)
{

    g_page_input_focus.store(false);
    g_browser_open.store(false);
    g_page_fullscreen.store(false);
    g_screencast_requested.store(false);
    g_keyboard_address_submit_pending = false;
    g_keyboard_address_navigation_pending = false;
    g_vr_keyboard_address_editing = false;
    g_keyboard_address_original_url.clear();

    g_vr_keyboard_active = false;
    g_vr_keyboard_address_target = false;
    g_vr_keyboard_multiline = false;
    g_vr_keyboard_password = false;
    g_vr_keyboard_shift = false;
    g_vr_keyboard_symbols = false;
    g_vr_keyboard_text.clear();
    g_vr_keyboard_caret = 0;
    g_vr_keyboard_selection_start = 0;
    g_vr_keyboard_selection_end = 0;
    set_local_status("Chrome window closed. The Tri_Player Browser panel was closed too.");
}

bool browser_view_is_open(void)
{

    return g_browser_open.load();
}

bool browser_view_vr_keyboard_active(void)
{

    return g_vr_keyboard_active;
}

void browser_view_vr_keyboard_draw(float width, float height)
{

    if (!g_vr_keyboard_active)
        return;

    const float scale = std::max(1.0f, width / static_cast<float>(browser_vr_keyboard_layout::canvas_width_px));
    const float keyboard_width = width * 0.96f;
    const float keyboard_left = (width - keyboard_width) * 0.5f;
    const float board_width = keyboard_width * 0.94f;
    const float board_left = (keyboard_width - board_width) * 0.5f;
    // Reference layout: 11 key-widths + 10 gaps span the board (10 letters + backspace),
    // with the gap about 0.16 of a key width. Same gap is used horizontally and vertically.
    constexpr float gap_ratio = 0.16f;
    const float unit_width = board_width / (11.0f + 10.0f * gap_ratio);
    const float key_gap = unit_width * gap_ratio;
    const float key_height = 78.0f * scale;
    // Anchor the key block just above the grab bar so all spare height goes to the top margin.
    const float grab_top = height - 43.0f * scale;       // same position the grab bar is drawn at
    const float grab_clearance = 10.0f * scale;           // gap between the bottom row and the grab bar
    const float key_block_height = key_height * 4.0f + key_gap * 3.0f;
    const float keyboard_y = std::max(20.0f * scale, grab_top - grab_clearance - key_block_height);

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(key_gap, key_gap));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f * scale, 8.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 1.5f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.035f, 0.045f, 0.070f, 0.88f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.20f, 0.29f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.32f, 0.44f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.55f, 0.61f, 0.72f, 0.48f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.91f, 0.93f, 0.97f, 0.98f));
    ImGui::Begin("VRKeyboard", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBackground);
    ImGui::SetWindowFontScale(scale);

    const ImVec2 window_pos = ImGui::GetWindowPos();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImVec2 board_min(window_pos.x + keyboard_left + board_left - 10.0f * scale,
                           window_pos.y + keyboard_y - 14.0f * scale);
    const ImVec2 board_max(window_pos.x + keyboard_left + board_left + board_width + 10.0f * scale,
                           window_pos.y + height - 12.0f * scale);
    draw_list->AddRectFilled(board_min, board_max, IM_COL32(5, 9, 16, 196), 20.0f * scale);
    draw_list->AddRect(board_min, board_max, IM_COL32(150, 170, 198, 76), 20.0f * scale, 0, 1.0f * scale);

    const auto draw_key = [&](const std::string& label, const std::string& value,
                              float key_width, bool same_line, bool highlighted = false)
    {

        if (same_line)
            ImGui::SameLine(0.0f, key_gap);
        if (highlighted)
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.13f, 0.19f, 0.94f));
        if (ImGui::Button(label.c_str(), ImVec2(key_width, key_height)))
            insert_vr_keyboard_text(value);
        if (highlighted)
            ImGui::PopStyleColor();
    };

    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left, keyboard_y));
    const char* top_row = g_vr_keyboard_symbols ? "!@#$%^&*()" : "qwertzuiop";
    for (int i = 0; i < 10; ++i)
    {

        char value = top_row[i];
        if (!g_vr_keyboard_symbols && g_vr_keyboard_shift)
            value = static_cast<char>(value - 'a' + 'A');
        const std::string key(1, value);
        draw_key(key, key, unit_width, i != 0);
    }

    // Backspace: same width as a letter key, fills the right end of the top row.
    // Fires on press, then repeats while held.
    ImGui::SameLine(0.0f, key_gap);
    ImGui::Button("back##vr_backspace", ImVec2(unit_width, key_height));
    {
        if (ImGui::IsItemActivated())
        {
            backspace_vr_keyboard_text();
            g_vr_keyboard_backspace_hold_seconds = 0.0f;
            g_vr_keyboard_backspace_repeat_seconds = 0.0f;
        }
        else if (ImGui::IsItemActive())
        {
            constexpr float repeat_delay = 0.45f;
            constexpr float repeat_interval = 0.05f;
            g_vr_keyboard_backspace_hold_seconds += ImGui::GetIO().DeltaTime;
            if (g_vr_keyboard_backspace_hold_seconds >= repeat_delay)
            {
                g_vr_keyboard_backspace_repeat_seconds += ImGui::GetIO().DeltaTime;
                while (g_vr_keyboard_backspace_repeat_seconds >= repeat_interval)
                {
                    backspace_vr_keyboard_text();
                    g_vr_keyboard_backspace_repeat_seconds -= repeat_interval;
                }
            }
        }
        else
        {
            g_vr_keyboard_backspace_hold_seconds = 0.0f;
            g_vr_keyboard_backspace_repeat_seconds = 0.0f;
        }
    }

    // Home row: slight indent, 9 letter keys, return fills the rest of the row.
    const float home_indent = unit_width * 0.45f;
    const float home_width = unit_width;
    const float return_width = board_width - home_indent - 9.0f * home_width - 9.0f * key_gap;
    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left + home_indent,
                               keyboard_y + key_height + key_gap));
    const char* home_row = g_vr_keyboard_symbols ? "-_+=[]{}?" : "asdfghjkl";
    for (int i = 0; i < 9; ++i)
    {

        char value = home_row[i];
        if (!g_vr_keyboard_symbols && g_vr_keyboard_shift)
            value = static_cast<char>(value - 'a' + 'A');
        const std::string key(1, value);
        draw_key(key, key, home_width, i != 0);
    }
    ImGui::SameLine(0.0f, key_gap);
    if (ImGui::Button("return", ImVec2(return_width, key_height)))
    {

        if (g_vr_keyboard_multiline)
            insert_vr_keyboard_text("\n");
        else
            finish_vr_keyboard(true);
    }

    const float left_shift_width = unit_width;
    const float right_shift_width = unit_width * 1.3f;
    const float bottom_letter_width =
        (board_width - left_shift_width - right_shift_width - 10.0f * key_gap) / 9.0f;
    const float punctuation_width = bottom_letter_width;
    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left,
                               keyboard_y + (key_height + key_gap) * 2.0f));
    if (ImGui::Button("SHIFT##shift_left", ImVec2(left_shift_width, key_height)))
        g_vr_keyboard_shift = !g_vr_keyboard_shift;
    const char* bottom_row = g_vr_keyboard_symbols ? ",;:/\\<>" : "yxcvbnm";
    for (int i = 0; i < 7; ++i)
    {

        char value = bottom_row[i];
        if (!g_vr_keyboard_symbols && g_vr_keyboard_shift)
            value = static_cast<char>(value - 'a' + 'A');
        const std::string key(1, value);
        draw_key(key, key, bottom_letter_width, true);
    }
    draw_key(g_vr_keyboard_symbols ? "?" : ",",
             g_vr_keyboard_symbols ? "?" : ",", punctuation_width, true);
    draw_key(g_vr_keyboard_symbols ? "!" : ".",
             g_vr_keyboard_symbols ? "!" : ".", punctuation_width, true);
    ImGui::SameLine(0.0f, key_gap);
    if (ImGui::Button("SHIFT##shift_right", ImVec2(right_shift_width, key_height)))
        g_vr_keyboard_shift = !g_vr_keyboard_shift;

    const float bottom_y = keyboard_y + (key_height + key_gap) * 3.0f;
    const float sym_width = unit_width * 1.73f;
    const float com_width = unit_width * 1.07f;
    const float dash_width = unit_width * 1.22f;
    const float smiley_width = unit_width * 1.22f;
    const float hide_width = unit_width * 1.60f;
    const float space_width = board_width - sym_width - com_width - dash_width -
                              smiley_width - hide_width - 5.0f * key_gap;
    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left, bottom_y));
    if (ImGui::Button(g_vr_keyboard_symbols ? "ABC" : "&123",
                      ImVec2(sym_width, key_height)))
        g_vr_keyboard_symbols = !g_vr_keyboard_symbols;
    draw_key(".com", ".com", com_width, true, true);
    draw_key("space", " ", space_width, true);
    draw_key("-", "-", dash_width, true);
    draw_key(":-)", ":-)", smiley_width, true);
    ImGui::SameLine(0.0f, key_gap);
    if (ImGui::Button("exit", ImVec2(hide_width, key_height)))
        finish_vr_keyboard(false);

    const float grab_width = 138.0f * scale;
    const float grab_height = 9.0f * scale;
    const ImVec2 grab_min(window_pos.x + (width - grab_width) * 0.5f,
                          window_pos.y + height - 43.0f * scale);
    const ImVec2 grab_max(grab_min.x + grab_width, grab_min.y + grab_height);
    draw_list->AddRectFilled(grab_min, grab_max, IM_COL32(190, 202, 220, 190), grab_height * 0.5f);

    ImGui::End();
    ImGui::PopStyleColor(7);
    ImGui::PopStyleVar(7);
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

        const ImVec2 image_max(image_min.x + content_size.x, image_min.y + content_size.y);
        const bool image_hovered = io.MousePos.x >= image_min.x && io.MousePos.x < image_max.x &&
                                   io.MousePos.y >= image_min.y && io.MousePos.y < image_max.y;
        dispatch_page_mouse(io, image_min, content_size, image_hovered, false);
        if (image_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {

            g_page_input_focus.store(true);
        }

    }
    else
    {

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

    process_focused_editable_query(surface);

    const bool keyboard_submitted_text = g_keyboard_address_submit_pending;
    g_keyboard_address_submit_pending = false;

    if (ImGui::IsKeyReleased(ImGuiKey_L))
    {

        g_suppress_ctrl_l_until_release = false;
    }
    if (ImGui::IsKeyReleased(ImGuiKey_V))
    {

        g_suppress_ctrl_v_until_release = false;
    }

    const bool address_shortcut = io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_L, false);

    if (address_shortcut)
    {

        g_page_input_focus.store(false);
        g_suppress_ctrl_l_until_release = true;
    }

    const float vr_toolbar_scale = surface == BrowserRenderSurface::VR
        ? std::max(1.0f, io.DisplaySize.x / 1600.0f) : 1.0f;
    const ImGuiStyle& base_style = ImGui::GetStyle();
    const float base_frame_height = ImGui::GetFrameHeight();
    const float frame_height = base_frame_height * vr_toolbar_scale;
    const float close_width = std::max(62.0f * vr_toolbar_scale, frame_height * 2.1f);
    const ImVec2 toolbar_window_padding(base_style.WindowPadding.x * vr_toolbar_scale,
                                        base_style.WindowPadding.y * vr_toolbar_scale);
    const ImVec2 toolbar_frame_padding(base_style.FramePadding.x * vr_toolbar_scale,
                                       base_style.FramePadding.y * vr_toolbar_scale);
    const ImVec2 toolbar_item_spacing(base_style.ItemSpacing.x * vr_toolbar_scale,
                                      base_style.ItemSpacing.y * vr_toolbar_scale);
    const ImVec2 toolbar_item_inner_spacing(base_style.ItemInnerSpacing.x * vr_toolbar_scale,
                                            base_style.ItemInnerSpacing.y * vr_toolbar_scale);
    const float toolbar_child_rounding = base_style.ChildRounding * vr_toolbar_scale;
    const float toolbar_child_border_size = base_style.ChildBorderSize * vr_toolbar_scale;
    const float toolbar_frame_rounding = base_style.FrameRounding * vr_toolbar_scale;
    const float toolbar_frame_border_size = base_style.FrameBorderSize * vr_toolbar_scale;
    const float toolbar_vertical_padding = std::max(0.0f, base_style.WindowPadding.y) * vr_toolbar_scale;
    const float toolbar_height = frame_height + toolbar_vertical_padding * 2.0f;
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

    if (g_keyboard_address_navigation_pending && current_url != g_keyboard_address_original_url)
    {

        g_keyboard_address_navigation_pending = false;
        g_keyboard_address_original_url.clear();
    }

    const bool address_focus_request = address_shortcut;
    if (!g_address_initialized || (!ImGui::IsAnyItemActive() &&
        !address_focus_request && !keyboard_submitted_text &&
        !g_keyboard_address_navigation_pending && !g_vr_keyboard_address_editing))
    {

        strncpy_s(g_address_buffer, sizeof(g_address_buffer), current_url.c_str(), _TRUNCATE);
        g_address_initialized = true;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, toolbar_window_padding);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, toolbar_frame_padding);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, toolbar_item_spacing);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, toolbar_item_inner_spacing);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, toolbar_child_rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, toolbar_child_border_size);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, toolbar_frame_rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, toolbar_frame_border_size);

    ImGui::BeginChild("BrowserToolbar", ImVec2(0.0f, toolbar_height),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::SetWindowFontScale(vr_toolbar_scale);

    auto draw_navigation_button = [&](const char* id, unsigned int texture,
                                      const char* fallback, const char* tooltip) -> bool
    {
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(frame_height, frame_height));
        const ImVec2 button_min = ImGui::GetItemRectMin();
        const ImVec2 button_max = ImGui::GetItemRectMax();

        ImDrawList* draw = ImGui::GetWindowDrawList();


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
    const float toolbar_close_width = surface == BrowserRenderSurface::VR ? 0.0f : close_width;
    const float reserved_width = toolbar_close_width + bp_indicator_width +
        (cdp_client_is_loading() ? 74.0f * vr_toolbar_scale + item_spacing : 0.0f) +
        bookmark_button_width + item_spacing;
    const float address_width = std::max(80.0f * vr_toolbar_scale,
        ImGui::GetContentRegionAvail().x - reserved_width);
    ImGui::SetNextItemWidth(address_width);

    if (address_focus_request)
    {

        ImGui::SetKeyboardFocusHere();
    }

    const ImGuiID address_id = ImGui::GetID("##BrowserAddress");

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
        invalidate_focused_editable_query();
    }
    if (address_pointer_released)
    {

        std::uint32_t selection_start = static_cast<std::uint32_t>(std::strlen(g_address_buffer));
        std::uint32_t selection_end = selection_start;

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

        ImGui::ClearActiveID();
        begin_vr_keyboard(true, std::string(g_address_buffer), false, false,
                          selection_start, selection_end);
        set_local_status("VR keyboard ready for the Browser address bar.");
    }
    if (surface == BrowserRenderSurface::VR && g_vr_keyboard_active &&
        g_vr_keyboard_address_target &&
        g_vr_keyboard_selection_start < g_vr_keyboard_selection_end)
    {

        const size_t selection_start = std::min(g_vr_keyboard_selection_start,
                                                g_vr_keyboard_text.size());
        const size_t selection_end = std::min(g_vr_keyboard_selection_end,
                                              g_vr_keyboard_text.size());
        if (selection_end > selection_start)
        {

            const char* text = g_vr_keyboard_text.c_str();
            const char* selected_begin = text + selection_start;
            const char* selected_end = text + selection_end;
            const ImVec2 prefix_size = ImGui::CalcTextSize(text, selected_begin, false);
            const ImVec2 selected_size = ImGui::CalcTextSize(selected_begin, selected_end, false);
            const ImVec2 field_min = ImGui::GetItemRectMin();
            const ImVec2 field_max = ImGui::GetItemRectMax();
            const ImGuiStyle& style = ImGui::GetStyle();
            const ImVec2 text_pos(field_min.x + style.FramePadding.x + prefix_size.x,
                                  field_min.y + style.FramePadding.y);
            const ImVec2 highlight_min(text_pos.x, text_pos.y);
            const ImVec2 highlight_max(text_pos.x + selected_size.x,
                                       text_pos.y + ImGui::GetFontSize());
            ImDrawList* draw_list = ImGui::GetWindowDrawList();
            draw_list->PushClipRect(field_min, field_max, true);
            draw_list->AddRectFilled(highlight_min, highlight_max,
                                     IM_COL32(42, 132, 255, 210));
            draw_list->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text_pos,
                               IM_COL32(255, 255, 255, 255), selected_begin, selected_end);
            draw_list->PopClipRect();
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
    ImGui::PopStyleVar(8);

    if (!g_browser_open.load())
    {

        return;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("BrowserContent", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 content_size = ImGui::GetContentRegionAvail();
    const float framebuffer_scale_x = std::max(0.1f, io.DisplayFramebufferScale.x);
    const float framebuffer_scale_y = std::max(0.1f, io.DisplayFramebufferScale.y);
    const bool vr_panel_layout_expanded = surface == BrowserRenderSurface::VR &&
        (io.DisplaySize.x > 1600.5f || io.DisplaySize.y > 1000.5f);
    if (vr_panel_layout_expanded)
    {

        g_vr_capture_window_resize_active = true;
    }
    const bool resize_chrome_window = surface != BrowserRenderSurface::VR;
    update_capture_size_from_panel_size(content_size, resize_chrome_window,
                                        surface == BrowserRenderSurface::VR && g_vr_capture_window_resize_active);
    if (surface == BrowserRenderSurface::VR && !vr_panel_layout_expanded &&
        g_vr_capture_window_resize_active)
    {

        const int target_width = std::clamp(static_cast<int>(std::lround(content_size.x * framebuffer_scale_x)), 320, 4096);
        const int target_height = std::clamp(static_cast<int>(std::lround(content_size.y * framebuffer_scale_y)), 240, 4096);
        if (cdp_client_is_viewport_matched(target_width, target_height))
        {

            g_vr_capture_window_resize_active = false;
        }
    }
    if (surface != BrowserRenderSurface::VR)
    {

        g_vr_capture_window_resize_active = false;
    }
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
        const bool image_hovered = io.MousePos.x >= image_min.x &&
                                   io.MousePos.x < image_min.x + image_size.x &&
                                   io.MousePos.y >= image_min.y &&
                                   io.MousePos.y < image_min.y + image_size.y;
        dispatch_page_mouse(io, image_min, image_size, image_hovered,
                            surface == BrowserRenderSurface::VR);
        if (image_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {

            g_page_input_focus.store(true);
        }
    }
    else
    {

        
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
