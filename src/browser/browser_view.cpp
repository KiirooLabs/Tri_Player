/*
 * Tri_Player - Embedded browser user interface.
 *
 * Draws and manages the Browser panel, including navigation, address entry,
 * page input, bookmarks, advisory manga-image inspection, original-image caching,
 * fullscreen behavior, and desktop/VR presentation.
 * Connects the UI to Chrome, CDP, frame capture, and the in-app VR keyboard.
 *
 * Notes:
 * - This is the browser UI/coordinator; Chrome process management, CDP
 *   transport, and frame capture are implemented in separate files.
 * - Keep background-thread results synchronized before using them in the UI.
 * - On the VR surface, browser toolbar text, button hit areas, spacing, and padding follow
 *   the logical panel scale so the controls remain proportionate as the panel grows.
 * - Toolbar scaling is presentation-only and does not increase the OpenXR framebuffer resolution.
 * - Original manga response bytes are cached in application data; opening them hands a saved
 *   path to the independent image viewer on the UI thread.
 */
#include "browser/browser_view.h"
#include "app/app_paths.h"
#include "ai/depth_inference.h"
#include "ai/depth_installer.h"
#include "browser/vr_keyboard_layout.h"

#include "browser/chrome_launcher.h"
#include "browser/cdp_client.h"
#include "browser/browser_capture.h"
#include "net/buttplug_server.h"
#include "core/log.h"
#include "media/image_viewer.h"
#include "media/media_player.h"
#include "media/manga_scene_renderer.h"
#include "imgui_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstddef>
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
    std::atomic<bool> g_initial_browser_navigation_checked{false};
    std::atomic<bool> g_browser_panel_visible{false};
    std::atomic<bool> g_page_input_focus{false};
    std::atomic<bool> g_page_fullscreen{false};
    std::atomic<bool> g_screencast_requested{false};
    bool g_vr_capture_window_resize_active = false;
    std::atomic<std::uint64_t> g_focused_editable_query_sequence{0};
    std::mutex g_focused_editable_query_mutex;

    std::mutex g_manga_inspection_mutex;
    bool g_manga_inspection_in_progress = false;
    bool g_manga_inspection_has_result = false;
    CdpPageImageInspection g_manga_inspection_result;

    std::mutex g_manga_capture_mutex;
    bool g_manga_capture_in_progress = false;
    bool g_manga_capture_has_result = false;
    std::string g_manga_capture_mime_type;
    std::string g_manga_capture_error;
    std::size_t g_manga_capture_byte_count = 0;
    std::filesystem::path g_manga_capture_saved_path;
    std::uint64_t g_manga_capture_generation = 0;
    std::string g_manga_last_auto_inspected_url;
    std::string g_manga_last_auto_captured_url;
    std::string g_manga_last_no_candidate_logged_url;
    bool g_manga_open_capture_when_saved = false;
    bool g_manga_browser_auto_view_enabled = false;
    bool g_manga_focus_emulation_enabled = false;
    std::string g_manga_inspection_retry_url;
    unsigned int g_manga_inspection_retry_attempts = 0;
    std::chrono::steady_clock::time_point g_manga_inspection_retry_after{};
    bool g_manga_panel_reinspection_pending = false;
    std::chrono::steady_clock::time_point g_manga_panel_reinspection_after{};
    bool g_manga_page_change_pending = false;
    bool g_manga_page_waiting_for_scene = false;
    std::string g_manga_page_wait_previous_url;
    std::string g_manga_page_wait_previous_image_url;
    std::chrono::steady_clock::time_point g_manga_page_wait_started{};
    std::filesystem::path g_manga_browser_display_image_path;
    std::atomic<bool> g_manga_depth_shutdown_pending{false};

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
    enum class VrKeyboardPage
    {

        Letters,
        Numbers,
        Symbols
    };

    VrKeyboardPage g_vr_keyboard_page = VrKeyboardPage::Letters;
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
    bool g_vr_page_mouse_drag_active = false;
    bool g_vr_page_mouse_drag_moved = false;
    unsigned int g_vr_page_mouse_drag_move_events = 0;
    double g_vr_page_mouse_drag_start_x = 0.0;
    double g_vr_page_mouse_drag_start_y = 0.0;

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

        return app_paths::user_data_file("browser_bookmarks.txt");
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
        g_vr_keyboard_page = VrKeyboardPage::Letters;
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
        g_vr_keyboard_page = VrKeyboardPage::Letters;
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

    std::string manga_cache_safe_component(const std::string& value,
                                           const std::string& fallback)
    {

        std::string result;
        result.reserve(std::min<std::size_t>(value.size(), 64));
        for (unsigned char character : value)
        {

            if (std::isalnum(character) || character == '-' || character == '_')
            {

                if (result.size() < 64)
                    result.push_back(static_cast<char>(character));
            }
            else if (!result.empty() && result.back() != '_' && result.size() < 64)
            {

                result.push_back('_');
            }
        }

        while (!result.empty() && result.back() == '_')
            result.pop_back();
        return result.empty() ? fallback : result;
    }

    std::filesystem::path manga_image_cache_root(void)
    {

        std::filesystem::path base_directory;
        wchar_t local_app_data[32768] = {};
        const DWORD local_app_data_length = GetEnvironmentVariableW(
            L"LOCALAPPDATA", local_app_data, static_cast<DWORD>(std::size(local_app_data)));
        if (local_app_data_length > 0 && local_app_data_length < std::size(local_app_data))
        {

            base_directory = local_app_data;
        }
        else
        {

            std::error_code directory_error;
            base_directory = std::filesystem::temp_directory_path(directory_error);
            if (directory_error)
            {

                directory_error.clear();
                base_directory = std::filesystem::current_path(directory_error);
                if (directory_error)
                    base_directory = L".";
            }
        }

        return base_directory / L"Tri_Player" / L"MangaCache";
    }

    std::filesystem::path manga_image_cache_path(const std::string& image_url,
                                                 const std::string& mime_type)
    {

        const std::size_t scheme_end = image_url.find("://");
        const std::size_t authority_start = scheme_end == std::string::npos
            ? 0 : scheme_end + 3;
        const std::size_t authority_end = image_url.find_first_of("/:?#", authority_start);
        std::string host;
        if (scheme_end != std::string::npos)
        {

            host = image_url.substr(authority_start,
                authority_end == std::string::npos
                    ? std::string::npos : authority_end - authority_start);
        }
        const std::size_t host_label_end = host.find('.');
        if (host_label_end != std::string::npos && host_label_end > 1 &&
            (host[0] == 'i' || host[0] == 't') &&
            std::all_of(host.begin() + 1, host.begin() + static_cast<std::ptrdiff_t>(host_label_end),
                [](unsigned char character) { return std::isdigit(character) != 0; }))
        {

            host.erase(0, host_label_end + 1);
        }
        host = manga_cache_safe_component(host, "page_source");

        const std::size_t path_start = scheme_end == std::string::npos
            ? std::string::npos : image_url.find('/', authority_start);
        const std::size_t path_end = path_start == std::string::npos
            ? std::string::npos : image_url.find_first_of("?#", path_start);
        const std::string url_path = path_start == std::string::npos
            ? std::string{} : image_url.substr(path_start,
                path_end == std::string::npos ? std::string::npos : path_end - path_start);
        const std::size_t last_slash = url_path.find_last_of('/');
        const std::string basename = last_slash == std::string::npos
            ? std::string{} : url_path.substr(last_slash + 1);
        const std::size_t extension_start = basename.find_last_of('.');
        std::string extension = extension_start == std::string::npos
            ? std::string{} : basename.substr(extension_start);
        std::transform(extension.begin(), extension.end(), extension.begin(),
            [](unsigned char character) { return static_cast<char>(std::tolower(character)); });

        const char* supported_extensions[] = {
            ".jpg", ".jpeg", ".png", ".webp", ".gif", ".bmp", ".tif", ".tiff", ".avif", ".heic", ".ico"
        };
        bool supported_extension = false;
        for (const char* supported : supported_extensions)
        {

            if (extension == supported)
            {

                supported_extension = true;
                break;
            }
        }

        std::string normalized_mime = mime_type;
        const std::size_t mime_parameters = normalized_mime.find(';');
        if (mime_parameters != std::string::npos)
            normalized_mime.resize(mime_parameters);
        std::transform(normalized_mime.begin(), normalized_mime.end(), normalized_mime.begin(),
            [](unsigned char character) { return static_cast<char>(std::tolower(character)); });

        std::string mime_extension;
        if (normalized_mime == "image/jpeg" || normalized_mime == "image/jpg") mime_extension = ".jpg";
        else if (normalized_mime == "image/png") mime_extension = ".png";
        else if (normalized_mime == "image/webp") mime_extension = ".webp";
        else if (normalized_mime == "image/gif") mime_extension = ".gif";
        else if (normalized_mime == "image/bmp") mime_extension = ".bmp";
        else if (normalized_mime == "image/tiff") mime_extension = ".tif";
        else if (normalized_mime == "image/avif") mime_extension = ".avif";
        else if (normalized_mime == "image/heic") mime_extension = ".heic";

        if (!mime_extension.empty())
        {

            extension = mime_extension;
        }
        else if (!supported_extension)
        {

            extension = ".img";
        }

        std::string image_stem = extension_start == std::string::npos
            ? std::string{"image"} : basename.substr(0, extension_start);
        image_stem = manga_cache_safe_component(image_stem, "image");
        const bool numeric_stem = !image_stem.empty() &&
            std::all_of(image_stem.begin(), image_stem.end(),
                [](unsigned char character) { return std::isdigit(character) != 0; });
        if (numeric_stem && image_stem.size() < 8)
        {

            image_stem.insert(0, 8 - image_stem.size(), '0');
        }

        std::string group;
        if (last_slash != std::string::npos && last_slash > 0)
        {

            const std::size_t previous_slash = url_path.find_last_of('/', last_slash - 1);
            group = url_path.substr(previous_slash == std::string::npos
                    ? 0 : previous_slash + 1,
                last_slash - (previous_slash == std::string::npos
                    ? 0 : previous_slash + 1));
        }
        group = manga_cache_safe_component(group, "uncategorized");

        std::uint64_t hash = 14695981039346656037ull;
        for (unsigned char character : image_url)
        {

            hash ^= character;
            hash *= 1099511628211ull;
        }
        std::ostringstream hash_text;
        hash_text << std::hex << std::setw(16) << std::setfill('0') << hash;

        return manga_image_cache_root() / host / group /
            (image_stem + "_" + hash_text.str() + extension);
    }

    std::filesystem::path find_manga_image_cache(const std::string& image_url)
    {

        const std::filesystem::path preferred_path = manga_image_cache_path(image_url, {});
        std::error_code error;
        if (std::filesystem::is_regular_file(preferred_path, error) && !error)
        {

            const std::uintmax_t size = std::filesystem::file_size(preferred_path, error);
            if (!error && size > 0)
                return preferred_path;
        }

        const std::string filename_stem = preferred_path.stem().string();
        const char* extensions[] = {
            ".jpg", ".jpeg", ".png", ".webp", ".gif", ".bmp", ".tif", ".tiff", ".avif", ".heic", ".ico", ".img"
        };
        for (const char* extension : extensions)
        {

            const std::filesystem::path candidate = preferred_path.parent_path() /
                (filename_stem + extension);
            error.clear();
            if (std::filesystem::is_regular_file(candidate, error) && !error)
            {

                const std::uintmax_t size = std::filesystem::file_size(candidate, error);
                if (!error && size > 0)
                    return candidate;
            }
        }

        return {};
    }

    bool save_manga_image_to_cache(const CdpPageImageCapture& capture,
                                   std::filesystem::path& saved_path,
                                   std::string& error_message)
    {

        if (capture.bytes.empty())
        {

            error_message = "Chrome returned an empty image response.";
            return false;
        }

        const std::filesystem::path target_path =
            manga_image_cache_path(capture.image_url, capture.mime_type);
        std::error_code filesystem_error;
        std::filesystem::create_directories(target_path.parent_path(), filesystem_error);
        if (filesystem_error)
        {

            error_message = "Could not create the manga image cache directory: " +
                filesystem_error.message();
            return false;
        }

        if (std::filesystem::is_regular_file(target_path, filesystem_error) && !filesystem_error)
        {

            const std::uintmax_t existing_size = std::filesystem::file_size(target_path, filesystem_error);
            if (!filesystem_error && existing_size == capture.bytes.size())
            {

                saved_path = target_path;
                return true;
            }
        }

        std::filesystem::path temporary_path = target_path;
        temporary_path += L".tmp";
        {

            std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
            if (!output)
            {

                error_message = "Could not open a temporary file in the manga image cache.";
                return false;
            }

            output.write(reinterpret_cast<const char*>(capture.bytes.data()),
                         static_cast<std::streamsize>(capture.bytes.size()));
            output.flush();
            if (!output)
            {

                output.close();
                std::error_code cleanup_error;
                std::filesystem::remove(temporary_path, cleanup_error);
                error_message = "Writing the original image to the cache failed.";
                return false;
            }
        }

        filesystem_error.clear();
        if (std::filesystem::exists(target_path, filesystem_error) && !filesystem_error)
        {

            std::filesystem::remove(target_path, filesystem_error);
        }
        if (!filesystem_error)
        {

            std::filesystem::rename(temporary_path, target_path, filesystem_error);
        }
        if (filesystem_error)
        {

            std::error_code cleanup_error;
            std::filesystem::remove(temporary_path, cleanup_error);
            error_message = "Could not finalize the cached manga image: " +
                filesystem_error.message();
            return false;
        }

        saved_path = target_path;
        return true;
    }

    void start_manga_page_inspection(void)
    {

        const std::string inspection_page_url = current_url_copy();
        {

            std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
            if (g_manga_inspection_in_progress)
            {

                return;
            }
            g_manga_inspection_in_progress = true;
            g_manga_inspection_has_result = false;
            g_manga_inspection_result = {};
        }
        {

            std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
            ++g_manga_capture_generation;
            g_manga_capture_in_progress = false;
            g_manga_capture_has_result = false;
            g_manga_capture_mime_type.clear();
            g_manga_capture_error.clear();
            g_manga_capture_byte_count = 0;
            g_manga_capture_saved_path.clear();
        }

        if (!cdp_client_inspect_page_images([](const CdpPageImageInspection& inspection)
            {

                std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
                g_manga_inspection_result = inspection;
                g_manga_inspection_has_result = true;
                g_manga_inspection_in_progress = false;
            }))
        {

            {

                std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
                g_manga_inspection_in_progress = false;
                g_manga_inspection_has_result = true;
                g_manga_inspection_result.page_url = inspection_page_url;
                g_manga_inspection_result.error = "The browser is not ready or an inspection is already running.";
            }
            set_local_status("Could not inspect webpage images. Wait for the page to finish loading, then retry.");
        }
    }

    void start_manga_original_image_capture(const std::string& image_url,
                                            std::size_t dom_index)
    {

        const std::filesystem::path cached_path = find_manga_image_cache(image_url);
        if (!cached_path.empty())
        {

            std::error_code file_error;
            const std::uintmax_t cached_size = std::filesystem::file_size(cached_path, file_error);
            if (!file_error && cached_size > 0)
            {

                {

                    std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
                    if (g_manga_capture_in_progress)
                        return;

                    ++g_manga_capture_generation;
                    g_manga_capture_in_progress = false;
                    g_manga_capture_has_result = true;
                    const std::string cached_extension = cached_path.extension().string();
                    g_manga_capture_mime_type = cached_extension == ".webp" ? "image/webp" :
                        (cached_extension == ".jpg" || cached_extension == ".jpeg") ? "image/jpeg" :
                        cached_extension == ".png" ? "image/png" :
                        cached_extension == ".gif" ? "image/gif" :
                        cached_extension == ".bmp" ? "image/bmp" :
                        cached_extension == ".tif" || cached_extension == ".tiff" ? "image/tiff" :
                        cached_extension == ".avif" ? "image/avif" :
                        cached_extension == ".heic" ? "image/heic" : "cached image";
                    g_manga_capture_error.clear();
                    g_manga_capture_byte_count = static_cast<std::size_t>(cached_size);
                    g_manga_capture_saved_path = cached_path;
                }
                app_log("browser-image-capture", "Reusing cached original image path=%s bytes=%zu",
                        wide_to_utf8(cached_path.wstring()).c_str(), static_cast<std::size_t>(cached_size));
                set_local_status("This original manga image is already saved in the local cache.");
                return;
            }
        }

        std::uint64_t capture_generation = 0;
        {

            std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
            if (g_manga_capture_in_progress)
            {

                return;
            }
            capture_generation = ++g_manga_capture_generation;
            g_manga_capture_in_progress = true;
            g_manga_capture_has_result = false;
            g_manga_capture_mime_type.clear();
            g_manga_capture_error.clear();
            g_manga_capture_byte_count = 0;
            g_manga_capture_saved_path.clear();
        }

        if (!cdp_client_capture_page_image(image_url, dom_index,
            [capture_generation](const CdpPageImageCapture& capture)
            {

                std::filesystem::path saved_path;
                std::string error_message = capture.error;
                bool saved = false;
                if (error_message.empty())
                {

                    saved = save_manga_image_to_cache(capture, saved_path, error_message);
                }

                {

                    std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
                    if (capture_generation != g_manga_capture_generation)
                    {

                        return;
                    }
                    g_manga_capture_in_progress = false;
                    g_manga_capture_has_result = true;
                    g_manga_capture_mime_type = capture.mime_type;
                    g_manga_capture_error = error_message;
                    g_manga_capture_byte_count = saved
                        ? capture.bytes.size() : 0;
                    g_manga_capture_saved_path = saved ? saved_path : std::filesystem::path{};
                }

                if (saved)
                {

                    app_log("browser-image-capture", "Saved original image to cache path=%s mime=%s bytes=%zu",
                            wide_to_utf8(saved_path.wstring()).c_str(), capture.mime_type.c_str(),
                            capture.bytes.size());
                    set_local_status("Original manga image saved to the local cache.");
                }
                else
                {

                    app_log("browser-image-capture", "Could not save extracted image url=%s reason=%s",
                            capture.image_url.c_str(), error_message.c_str());
                    set_local_status("The original image was extracted but could not be saved to the local cache.");
                }
            }))
        {

            {

                std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
                if (capture_generation != g_manga_capture_generation)
                {

                    return;
                }
                g_manga_capture_in_progress = false;
                g_manga_capture_has_result = true;
                g_manga_capture_error =
                    "The original response is not available yet. Wait for the image to finish loading, then inspect and retry.";
                g_manga_capture_saved_path.clear();
            }
            set_local_status("Could not retrieve the original image bytes. Wait for the image to finish loading, then retry.");
        }
    }

    bool is_internal_browser_url(const std::string& url)
    {

        return url.empty() || url == "about:blank" ||
            url.rfind("chrome://", 0) == 0 || url.rfind("edge://", 0) == 0;
    }

    void set_manga_reader_focus_emulation(bool enabled, bool force = false)
    {

        if ((!force && g_manga_focus_emulation_enabled == enabled) || !cdp_client_is_page_ready())
            return;

        if (cdp_client_set_focus_emulation_enabled(enabled))
        {

            g_manga_focus_emulation_enabled = enabled;
            app_log("browser-manga-control", "Hidden manga reader page focus emulation %s without bringing Chrome to the foreground",
                    enabled ? "enabled" : "disabled");
        }
    }

    bool manga_inspection_has_accepted_selection(const CdpPageImageInspection& inspection,
                                                  const std::string& page_url)
    {

        if (inspection.page_url != page_url || inspection.selected_index < 0 ||
            static_cast<std::size_t>(inspection.selected_index) >= inspection.candidates.size())
        {

            return false;
        }

        const CdpPageImageCandidate& selected =
            inspection.candidates[static_cast<std::size_t>(inspection.selected_index)];
        return selected.accepted && selected.complete && selected.natural_width > 1 &&
            selected.natural_height > 1 && !selected.selected_src.empty();
    }

    void clear_manga_page_change_wait(const char* reason)
    {

        if (!g_manga_page_change_pending)
            return;

        app_log("browser-manga-control", "Manga page-turn lock released: %s",
                reason ? reason : "unspecified reason");
        g_manga_page_change_pending = false;
        g_manga_page_waiting_for_scene = false;
        g_manga_page_wait_previous_url.clear();
        g_manga_page_wait_previous_image_url.clear();
        g_manga_page_wait_started = {};
    }

    void begin_manga_page_change_wait(void)
    {

        if (g_manga_page_change_pending)
            return;

        g_manga_page_change_pending = true;
        g_manga_page_waiting_for_scene = false;
        g_manga_page_wait_previous_url = current_url_copy();
        g_manga_page_wait_previous_image_url.clear();
        {

            std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
            if (g_manga_inspection_has_result &&
                g_manga_inspection_result.page_url == g_manga_page_wait_previous_url)
            {

                const int selected_index = g_manga_inspection_result.selected_index;
                if (selected_index >= 0 && static_cast<std::size_t>(selected_index) <
                    g_manga_inspection_result.candidates.size())
                {

                    g_manga_page_wait_previous_image_url =
                        g_manga_inspection_result.candidates[static_cast<std::size_t>(selected_index)].selected_src;
                }
            }
        }
        g_manga_page_wait_started = std::chrono::steady_clock::now();
        app_log("browser-manga-control", "Manga page-turn locked until the current image is ready");
    }

    void mark_manga_page_image_opened(const std::filesystem::path& image_path)
    {

        g_manga_browser_display_image_path = image_path.lexically_normal();
        if (!g_manga_page_change_pending)
            return;

        g_manga_page_waiting_for_scene = true;
        g_manga_page_wait_started = std::chrono::steady_clock::now();
        app_log("browser-manga-control", "Captured manga image opened; page-turn is waiting for image processing");
    }

    void update_manga_page_change_wait(void)
    {

        if (!g_manga_page_change_pending)
            return;

        if (!g_manga_browser_auto_view_enabled || !depth_inference_is_enabled())
        {

            clear_manga_page_change_wait(g_manga_browser_auto_view_enabled
                ? "flat image is ready without depth processing"
                : "manga reader was stopped");
            return;
        }

        const ImageViewerState& image_state = image_viewer_get_state();
        const auto now = std::chrono::steady_clock::now();
        if (g_manga_page_waiting_for_scene)
        {

            if (image_state.loaded && manga_scene_renderer_is_open_for_source(image_state.path))
            {

                clear_manga_page_change_wait("current image 2.5D scene is ready");
                return;
            }

            const DepthInferenceSnapshot depth_state = depth_inference_get_snapshot();
            if (image_state.loaded && depth_state.failed && depth_state.input_path == image_state.path)
            {

                clear_manga_page_change_wait("depth inference failed; retaining the flat image so navigation can recover");
                return;
            }

            if (now - g_manga_page_wait_started >= std::chrono::seconds(20) &&
                image_state.loaded && depth_state.completed &&
                depth_state.input_path == image_state.path &&
                !manga_scene_renderer_is_open_for_source(image_state.path))
            {

                clear_manga_page_change_wait("2.5D scene preparation timed out; retaining the flat image so navigation can recover");
                return;
            }
            return;
        }

        bool capture_in_progress = false;
        bool capture_has_error = false;
        {

            std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
            capture_in_progress = g_manga_capture_in_progress;
            capture_has_error = g_manga_capture_has_result && !g_manga_capture_error.empty();
        }
        if (capture_in_progress || g_manga_open_capture_when_saved)
            return;

        if (capture_has_error)
        {

            clear_manga_page_change_wait("original image capture failed; navigation can be retried");
            return;
        }

        const std::string current_url = current_url_copy();
        bool inspection_ready = false;
        bool candidate_changed = false;
        bool current_page_has_candidate = false;
        {

            std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
            inspection_ready = g_manga_inspection_has_result && !g_manga_inspection_in_progress &&
                g_manga_inspection_result.page_url == current_url;
            if (inspection_ready)
            {

                const int selected_index = g_manga_inspection_result.selected_index;
                if (selected_index >= 0 && static_cast<std::size_t>(selected_index) <
                    g_manga_inspection_result.candidates.size())
                {

                    const CdpPageImageCandidate& selected =
                        g_manga_inspection_result.candidates[static_cast<std::size_t>(selected_index)];
                    current_page_has_candidate = selected.accepted && !selected.selected_src.empty();
                    candidate_changed = selected.selected_src != g_manga_page_wait_previous_image_url;
                }
            }
        }
        if (current_url != g_manga_page_wait_previous_url)
        {

            if (inspection_ready && !current_page_has_candidate &&
                g_manga_inspection_retry_attempts >= 12)
            {

                clear_manga_page_change_wait("the destination page has no loaded manga image after all inspection retries");
            }
            return;
        }
        if (inspection_ready && candidate_changed)
            return;

        if (now - g_manga_page_wait_started >= std::chrono::seconds(3))
        {

            clear_manga_page_change_wait("the browser click did not navigate to another manga image");
        }
    }

    void maybe_start_manga_page_inspection(const std::string& current_url)
    {

        if (!cdp_client_is_page_ready() || is_internal_browser_url(current_url))
            return;

        const auto now = std::chrono::steady_clock::now();
        bool inspection_in_progress = false;
        bool inspection_has_result = false;
        bool inspection_has_candidate = false;
        {

            std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
            inspection_in_progress = g_manga_inspection_in_progress;
            inspection_has_result = g_manga_inspection_has_result;
            if (inspection_has_result)
            {

                inspection_has_candidate = manga_inspection_has_accepted_selection(
                    g_manga_inspection_result, current_url);
            }
        }

        if (inspection_in_progress)
            return;

        if (g_manga_panel_reinspection_pending)
        {

            if (now < g_manga_panel_reinspection_after)
                return;

            bool capture_in_progress = false;
            {

                std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
                capture_in_progress = g_manga_capture_in_progress;
            }
            if (capture_in_progress || g_manga_open_capture_when_saved)
                return;

            g_manga_panel_reinspection_pending = false;
            g_manga_inspection_retry_url = current_url;
            g_manga_inspection_retry_attempts = 0;
            g_manga_inspection_retry_after = now + std::chrono::milliseconds(750);
            set_manga_reader_focus_emulation(true, true);
            app_log("browser-manga-control", "Refreshing manga image bounds and page focus after reopening the Browser panel");
            start_manga_page_inspection();
            return;
        }

        if (g_manga_inspection_retry_url != current_url)
        {

            g_manga_inspection_retry_url = current_url;
            g_manga_inspection_retry_attempts = 0;
            g_manga_inspection_retry_after = now + std::chrono::milliseconds(750);
        }

        if (current_url != g_manga_last_auto_inspected_url)
        {

            g_manga_last_auto_inspected_url = current_url;
            g_manga_last_auto_captured_url.clear();
            g_manga_last_no_candidate_logged_url.clear();
            g_manga_open_capture_when_saved = false;
            g_manga_inspection_retry_attempts = 0;
            g_manga_inspection_retry_after = now + std::chrono::milliseconds(750);
            app_log("browser-manga-control", "Inspecting manga page and waiting for its primary image: %s",
                    current_url.c_str());
            start_manga_page_inspection();
            return;
        }

        if (inspection_has_result && inspection_has_candidate)
        {

            g_manga_inspection_retry_attempts = 0;
            g_manga_last_no_candidate_logged_url.clear();
            return;
        }

        if (g_manga_inspection_retry_attempts >= 12 || now < g_manga_inspection_retry_after)
            return;

        ++g_manga_inspection_retry_attempts;
        g_manga_inspection_retry_after = now + std::chrono::milliseconds(750);
        if (g_manga_inspection_retry_attempts == 1 ||
            g_manga_inspection_retry_attempts == 4 ||
            g_manga_inspection_retry_attempts == 8 ||
            g_manga_inspection_retry_attempts == 12)
        {

            app_log("browser-manga-detect", "Retrying page image inspection because the primary manga image is not ready yet (attempt %u/12)",
                    g_manga_inspection_retry_attempts);
        }
        start_manga_page_inspection();
    }

    void update_background_manga_auto_view(void)
    {

        if (!g_browser_open.load() || !g_manga_browser_auto_view_enabled)
            return;

        if (!cdp_client_is_page_ready())
            return;

        set_manga_reader_focus_emulation(true);
        const std::string current_url = current_url_copy();
        if (is_internal_browser_url(current_url))
            return;

        maybe_start_manga_page_inspection(current_url);

        bool inspection_has_result = false;
        bool inspection_is_running = false;
        std::string inspection_page_url;
        std::string selected_image_url;
        std::size_t selected_dom_index = 0;
        bool selected_candidate_accepted = false;
        {

            std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
            inspection_has_result = g_manga_inspection_has_result;
            inspection_is_running = g_manga_inspection_in_progress;
            if (inspection_has_result)
            {

                inspection_page_url = g_manga_inspection_result.page_url;
                const int selected_index = g_manga_inspection_result.selected_index;
                if (selected_index >= 0 &&
                    static_cast<std::size_t>(selected_index) < g_manga_inspection_result.candidates.size())
                {

                    const CdpPageImageCandidate& selected =
                        g_manga_inspection_result.candidates[static_cast<std::size_t>(selected_index)];
                    selected_image_url = selected.selected_src;
                    selected_dom_index = selected.dom_index;
                    selected_candidate_accepted = selected.accepted;
                }
            }
        }

        if (inspection_has_result && !inspection_is_running &&
            inspection_page_url == current_url && selected_candidate_accepted &&
            !selected_image_url.empty() &&
            g_manga_last_auto_captured_url != current_url &&
            !g_manga_open_capture_when_saved)
        {

            g_manga_last_auto_captured_url = current_url;
            g_manga_open_capture_when_saved = true;
            begin_manga_page_change_wait();
            app_log("browser-manga-control", "Automatically capturing the next manga page for the reader: %s",
                    current_url.c_str());
            start_manga_original_image_capture(selected_image_url, selected_dom_index);
        }

        if (!g_manga_open_capture_when_saved)
            return;

        bool capture_in_progress = false;
        bool capture_has_result = false;
        std::string capture_error;
        std::filesystem::path capture_path;
        {

            std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
            capture_in_progress = g_manga_capture_in_progress;
            capture_has_result = g_manga_capture_has_result;
            if (capture_has_result)
            {

                capture_error = g_manga_capture_error;
                capture_path = g_manga_capture_saved_path;
            }
        }

        if (capture_in_progress || !capture_has_result)
            return;

        g_manga_open_capture_when_saved = false;
        if (capture_error.empty() && !capture_path.empty())
        {

            if (image_viewer_open(capture_path))
            {

                app_log("browser-image-capture", "Opened the next captured manga page in the image viewer: '%ls'",
                        capture_path.c_str());
                mark_manga_page_image_opened(capture_path);
            }
            else
            {

                set_local_status("The next manga image was captured, but the existing image viewer could not open it.");
                clear_manga_page_change_wait("next manga image could not be opened");
            }
        }
        else
        {

            set_local_status(capture_error.empty()
                ? "The next manga image capture did not produce a saved file."
                : capture_error);
            app_log("browser-image-capture", "Background manga page capture failed: %s",
                    capture_error.c_str());
            clear_manga_page_change_wait("background manga image capture failed");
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

    void consume_browser_depth_shutdown_request(void)
    {

        if (!g_manga_depth_shutdown_pending.exchange(false))
        {

            return;
        }

        g_manga_last_auto_inspected_url.clear();
        g_manga_last_auto_captured_url.clear();
        g_manga_last_no_candidate_logged_url.clear();
        g_manga_open_capture_when_saved = false;
        clear_manga_page_change_wait("Chrome browser connection closed");
        g_manga_focus_emulation_enabled = false;
        g_manga_inspection_retry_url.clear();
        g_manga_inspection_retry_attempts = 0;
        g_manga_panel_reinspection_pending = false;
        app_log("depth-inference", "Browser connection closed; master Depth setting remains unchanged and manga auto-view will resume on reconnect");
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

        constexpr double kVrClickDragThresholdPixels = 24.0;
        const bool vr_left_drag_candidate = detect_vr_text_fields &&
            g_vr_page_mouse_drag_active && g_mouse_captured[0];
        const double vr_drag_dx = page_x - g_vr_page_mouse_drag_start_x;
        const double vr_drag_dy = page_y - g_vr_page_mouse_drag_start_y;
        const bool vr_drag_threshold_crossed = vr_left_drag_candidate &&
            (vr_drag_dx * vr_drag_dx + vr_drag_dy * vr_drag_dy) >=
                kVrClickDragThresholdPixels * kVrClickDragThresholdPixels;
        const bool begin_vr_drag = vr_drag_threshold_crossed && !g_vr_page_mouse_drag_moved;
        const float movement_threshold = vr_left_drag_candidate && g_vr_page_mouse_drag_moved
            ? 0.05f : 0.5f;
        const bool pointer_moved =
            std::fabs(mouse.x - g_last_mouse_x) >= movement_threshold ||
            std::fabs(mouse.y - g_last_mouse_y) >= movement_threshold;
        const bool allow_pointer_move = !vr_left_drag_candidate ||
            g_vr_page_mouse_drag_moved || vr_drag_threshold_crossed;

        if (mouse_valid)
        {

            if (allow_pointer_move && (begin_vr_drag || pointer_moved))
            {

                const char* move_button = (buttons & 1) != 0 ? "left" :
                    ((buttons & 2) != 0 ? "right" :
                    ((buttons & 4) != 0 ? "middle" : "none"));
                const bool queued = cdp_client_dispatch_mouse_event(
                    "mouseMoved", page_x, page_y, move_button, buttons,
                    buttons != 0 ? 1 : 0, modifiers);
                if (vr_left_drag_candidate && (buttons & 1) != 0 && queued)
                {

                    g_vr_page_mouse_drag_moved = true;
                    ++g_vr_page_mouse_drag_move_events;
                }
            }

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
                const bool hover_queued = cdp_client_dispatch_mouse_event(
                    "mouseMoved", page_x, page_y, "none", buttons, 0, modifiers);
                const bool queued = cdp_client_dispatch_mouse_event(
                    "mousePressed", page_x, page_y, cdp_buttons[i], down_buttons,
                    click_count, modifiers);
                if (!hover_queued && detect_vr_text_fields)
                {

                    app_log("browser", "VR webpage pointer hover update could not be queued before press at %.1f, %.1f",
                            page_x, page_y);
                }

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

                    g_vr_page_mouse_drag_active = true;
                    g_vr_page_mouse_drag_moved = false;
                    g_vr_page_mouse_drag_move_events = 0;
                    g_vr_page_mouse_drag_start_x = page_x;
                    g_vr_page_mouse_drag_start_y = page_y;
                    app_log("browser", "VR webpage pointer press queued at %.1f, %.1f",
                            page_x, page_y);
                }
            }

            if (ImGui::IsMouseReleased(button) && g_mouse_captured[i])
            {

                const int up_buttons = buttons & ~button_masks[i];
                const bool preserve_vr_click_position = detect_vr_text_fields &&
                    button == ImGuiMouseButton_Left && g_vr_page_mouse_drag_active &&
                    !g_vr_page_mouse_drag_moved;
                const double release_x = preserve_vr_click_position
                    ? g_vr_page_mouse_drag_start_x : page_x;
                const double release_y = preserve_vr_click_position
                    ? g_vr_page_mouse_drag_start_y : page_y;
                const bool queued = cdp_client_dispatch_mouse_event(
                    "mouseReleased", release_x, release_y, cdp_buttons[i], up_buttons,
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

                    const double drag_dx = page_x - g_vr_page_mouse_drag_start_x;
                    const double drag_dy = page_y - g_vr_page_mouse_drag_start_y;
                    const double drag_distance = std::sqrt(drag_dx * drag_dx + drag_dy * drag_dy);
                    app_log("browser", "VR webpage pointer release %s at %.1f, %.1f; drag=%.1f px, movement events=%u, moved=%s",
                            queued ? "queued" : "not queued", page_x, page_y,
                            drag_distance, g_vr_page_mouse_drag_move_events,
                            g_vr_page_mouse_drag_moved ? "yes" : "no");
                    g_vr_page_mouse_drag_active = false;
                    g_vr_page_mouse_drag_moved = false;
                    g_vr_page_mouse_drag_move_events = 0;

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

void browser_view_clear_manga_cache(void)
{

    const std::filesystem::path cache_directory = manga_image_cache_root();
    std::error_code error;
    const std::uintmax_t removed_entries = std::filesystem::remove_all(cache_directory, error);
    if (error)
    {

        app_log("browser-image-capture", "Could not clear manga image cache path=%s reason=%s",
                wide_to_utf8(cache_directory.wstring()).c_str(), error.message().c_str());
        return;
    }

    app_log("browser-image-capture", "Cleared manga image cache path=%s removed_entries=%llu",
            wide_to_utf8(cache_directory.wstring()).c_str(),
            static_cast<unsigned long long>(removed_entries));
}

void browser_view_open(void)
{

    g_browser_open.store(true);
    g_browser_panel_visible.store(true);
    if (!g_manga_browser_auto_view_enabled)
        g_page_input_focus.store(false);
    else
    {

        g_page_input_focus.store(true);
        set_manga_reader_focus_emulation(true);
    }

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
    g_vr_keyboard_page = VrKeyboardPage::Letters;
    g_vr_keyboard_text.clear();
    g_vr_keyboard_caret = 0;
    g_vr_keyboard_selection_start = 0;
    g_vr_keyboard_selection_end = 0;
    g_mouse_captured[0] = g_mouse_captured[1] = g_mouse_captured[2] = false;
    g_address_pointer_captured = false;
    g_last_mouse_x = g_last_mouse_y = -1.0f;

    start_browser_session();
    if (g_manga_browser_auto_view_enabled)
    {

        g_page_input_focus.store(true);
        set_manga_reader_focus_emulation(true, true);
        g_manga_panel_reinspection_pending = true;
        g_manga_panel_reinspection_after = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(750);
        app_log("browser-manga-control", "Browser panel reopened; manga reader focus restored and image bounds refresh scheduled");
    }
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

    if (g_manga_browser_auto_view_enabled)
    {

        browser_view_hide();
        return;
    }

    g_browser_panel_visible.store(false);
    set_manga_reader_focus_emulation(false);
    g_manga_last_auto_inspected_url.clear();
    g_manga_last_auto_captured_url.clear();
    g_manga_last_no_candidate_logged_url.clear();
    g_manga_open_capture_when_saved = false;
    g_manga_browser_auto_view_enabled = false;
    clear_manga_page_change_wait("Browser reader was closed");
    g_manga_inspection_retry_url.clear();
    g_manga_inspection_retry_attempts = 0;
    g_manga_panel_reinspection_pending = false;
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
    g_vr_keyboard_page = VrKeyboardPage::Letters;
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

void browser_view_hide(void)
{

    g_browser_panel_visible.store(false);
    release_captured_page_mouse_buttons();
    g_address_pointer_captured = false;
    g_last_mouse_x = -1.0f;
    g_last_mouse_y = -1.0f;
    g_vr_keyboard_active = false;
    g_vr_keyboard_address_editing = false;
    if (g_manga_browser_auto_view_enabled)
    {

        g_page_input_focus.store(true);
        set_manga_reader_focus_emulation(true);
    }
    browser_view_set_capture_visible(false);
    app_log("browser", "VR Browser panel hidden; Chrome session and hidden manga reader remain active without raising the Chrome window");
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
    g_browser_panel_visible.store(false);
    g_manga_focus_emulation_enabled = false;
    g_manga_panel_reinspection_pending = false;
    g_manga_inspection_retry_url.clear();
    g_manga_inspection_retry_attempts = 0;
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
    g_vr_keyboard_page = VrKeyboardPage::Letters;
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

    g_initial_browser_navigation_checked.store(false);
    {

        std::lock_guard<std::mutex> lock(g_view_mutex);
        g_current_url = "about:blank";
    }

    g_browser_panel_visible.store(false);
    g_manga_depth_shutdown_pending.store(true);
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
    g_vr_keyboard_page = VrKeyboardPage::Letters;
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

bool browser_view_is_panel_visible(void)
{

    return g_browser_panel_visible.load();
}

bool browser_view_vr_manga_auto_view_active(void)
{

    return g_browser_open.load() && g_manga_browser_auto_view_enabled;
}

bool browser_view_vr_manga_reader_owns_current_image(void)
{

    if (g_manga_browser_display_image_path.empty())
    {

        return false;
    }

    const std::filesystem::path browser_path =
        g_manga_browser_display_image_path.lexically_normal();
    if (manga_scene_renderer_is_open_for_source(browser_path))
        return true;

    const ImageViewerState& image_state = image_viewer_get_state();
    if (!image_state.loaded || image_state.path.empty())
        return false;

    const std::wstring current_path = image_state.path.lexically_normal().wstring();
    const std::wstring browser_path_string = browser_path.wstring();
    return _wcsicmp(current_path.c_str(), browser_path_string.c_str()) == 0;
}

bool browser_view_vr_manga_page_ready(void)
{

    if (!browser_view_vr_manga_auto_view_active() || g_manga_page_change_pending ||
        g_manga_open_capture_when_saved)
    {

        return false;
    }

    {

        std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
        if (g_manga_capture_in_progress)
            return false;
    }

    const ImageViewerState& image_state = image_viewer_get_state();
    if (!image_state.loaded)
    {

        return false;
    }
    if (manga_scene_renderer_is_open_for_source(image_state.path))
    {

        return true;
    }

    const DepthInferenceSnapshot depth_state = depth_inference_get_snapshot();
    return !depth_state.enabled || (depth_state.failed && depth_state.input_path == image_state.path);
}

bool browser_view_vr_click_manga_page_quadrant(int direction)
{

    if (direction == 0 || !browser_view_vr_manga_page_ready() ||
        !cdp_client_is_page_ready())
    {

        return false;
    }

    const std::string current_url = current_url_copy();
    if (current_url.empty())
    {

        return false;
    }

    double image_left = 0.0;
    double image_top = 0.0;
    double image_width = 0.0;
    double image_height = 0.0;
    {

        std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
        if (g_manga_inspection_in_progress || !g_manga_inspection_has_result ||
            g_manga_inspection_result.page_url != current_url)
        {

            return false;
        }

        const int selected_index = g_manga_inspection_result.selected_index;
        if (selected_index < 0 ||
            static_cast<std::size_t>(selected_index) >= g_manga_inspection_result.candidates.size())
        {

            return false;
        }

        const CdpPageImageCandidate& candidate =
            g_manga_inspection_result.candidates[static_cast<std::size_t>(selected_index)];
        if (!candidate.accepted || candidate.selected_src.empty() ||
            !candidate.visible || !candidate.in_viewport ||
            candidate.displayed_width <= 1.0 || candidate.displayed_height <= 1.0)
        {

            return false;
        }

        image_left = candidate.position_x;
        image_top = candidate.position_y;
        image_width = candidate.displayed_width;
        image_height = candidate.displayed_height;
    }

    if (g_mouse_captured[0] || g_mouse_captured[1] || g_mouse_captured[2])
    {

        return false;
    }

    int viewport_width = 0;
    int viewport_height = 0;
    cdp_client_get_viewport_size(&viewport_width, &viewport_height);
    if (viewport_width <= 1 || viewport_height <= 1)
    {

        return false;
    }

    const double visible_left = std::max(0.0, image_left);
    const double visible_top = std::max(0.0, image_top);
    const double visible_right = std::min(static_cast<double>(viewport_width),
                                          image_left + image_width);
    const double visible_bottom = std::min(static_cast<double>(viewport_height),
                                           image_top + image_height);
    const double visible_width = visible_right - visible_left;
    const double visible_height = visible_bottom - visible_top;
    if (visible_width <= 1.0 || visible_height <= 1.0)
    {

        return false;
    }

    const double page_x = visible_left + visible_width *
        (direction < 0 ? 0.25 : 0.75);
    const double page_y = visible_top + visible_height * 0.50;
    set_manga_reader_focus_emulation(true, true);
    g_page_input_focus.store(true);
    if (!cdp_client_dispatch_mouse_event("mouseMoved", page_x, page_y,
                                          "none", 0, 0, 0))
    {

        return false;
    }

    if (!cdp_client_dispatch_mouse_event("mousePressed", page_x, page_y,
                                          "left", 1, 1, 0))
    {

        return false;
    }

    if (!cdp_client_dispatch_mouse_event("mouseReleased", page_x, page_y,
                                          "left", 0, 1, 0))
    {

        cdp_client_dispatch_mouse_event("mouseReleased", page_x, page_y,
                                          "left", 0, 1, 0);
        return false;
    }

    g_last_page_mouse_x = page_x;
    g_last_page_mouse_y = page_y;
    g_page_input_focus.store(true);
    begin_manga_page_change_wait();
    app_log("browser-manga-control", "VR joystick clicked %s manga-image quadrant at %.1f, %.1f image=%.1f,%.1f %.1fx%.1f visible=%.1f,%.1f %.1fx%.1f viewport=%dx%d",
            direction < 0 ? "left/back" : "right/forward", page_x, page_y,
            image_left, image_top, image_width, image_height,
            visible_left, visible_top, visible_width, visible_height,
            viewport_width, viewport_height);
    return true;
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
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.035f, 0.045f, 0.070f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.20f, 0.29f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.32f, 0.44f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.55f, 0.61f, 0.72f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.91f, 0.93f, 0.97f, 1.0f));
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
    draw_list->AddRectFilled(board_min, board_max, IM_COL32(5, 9, 16, 255), 20.0f * scale);
    draw_list->AddRect(board_min, board_max, IM_COL32(150, 170, 198, 255), 20.0f * scale, 0, 1.0f * scale);

    const auto draw_key = [&](const std::string& label, const std::string& value,
                              float key_width, bool same_line, bool highlighted = false)
    {

        if (same_line)
            ImGui::SameLine(0.0f, key_gap);
        if (highlighted)
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.13f, 0.19f, 1.0f));
        if (ImGui::Button(label.c_str(), ImVec2(key_width, key_height)))
            insert_vr_keyboard_text(value);
        if (highlighted)
            ImGui::PopStyleColor();
    };

    const bool letter_page = g_vr_keyboard_page == VrKeyboardPage::Letters;
    const bool number_page = g_vr_keyboard_page == VrKeyboardPage::Numbers;
    const bool symbol_page = g_vr_keyboard_page == VrKeyboardPage::Symbols;

    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left, keyboard_y));
    const char* top_row = letter_page ? "qwertzuiop" :
        (number_page ? (g_vr_keyboard_shift ? "!@#$%^&*()" : "1234567890") : "!@#$%^&*()");
    for (int i = 0; i < 10; ++i)
    {

        char value = top_row[i];
        if (letter_page && g_vr_keyboard_shift)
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
    const char* home_row = letter_page ? "asdfghjkl" :
        (number_page ? "@#$%&?+()" : "\"_+=[]{}?");
    for (int i = 0; i < 9; ++i)
    {

        char value = home_row[i];
        if (letter_page && g_vr_keyboard_shift)
            value = static_cast<char>(value - 'a' + 'A');
        const std::string key(1, value);
        draw_key(key, key, home_width, i != 0);
    }
    ImGui::SameLine(0.0f, key_gap);
    if (ImGui::Button("return", ImVec2(return_width, key_height)))
        finish_vr_keyboard(true);

    const float left_shift_width = unit_width;
    const float right_shift_width = unit_width * 1.3f;
    const float bottom_letter_width =
        (board_width - left_shift_width - right_shift_width - 10.0f * key_gap) / 9.0f;
    const float punctuation_width = bottom_letter_width;
    ImGui::SetCursorPos(ImVec2(keyboard_left + board_left,
                               keyboard_y + (key_height + key_gap) * 2.0f));
    if (symbol_page)
        draw_key("`", "`", left_shift_width, false);
    else if (ImGui::Button("SHIFT##shift_left", ImVec2(left_shift_width, key_height)))
        g_vr_keyboard_shift = !g_vr_keyboard_shift;
    const char* bottom_row = letter_page ? "yxcvbnm" :
        (number_page ? "*/=;:'\"" : ",;:/\\<>");
    for (int i = 0; i < 7; ++i)
    {

        char value = bottom_row[i];
        if (letter_page && g_vr_keyboard_shift)
            value = static_cast<char>(value - 'a' + 'A');
        const std::string key(1, value);
        draw_key(key, key, bottom_letter_width, true);
    }
    const char* left_punctuation = letter_page ? "," : (number_page ? "." : "~");
    const char* right_punctuation = letter_page ? "." : (number_page ? "," : "|");
    draw_key(left_punctuation, left_punctuation, punctuation_width, true);
    draw_key(right_punctuation, right_punctuation, punctuation_width, true);
    ImGui::SameLine(0.0f, key_gap);
    if (symbol_page)
        draw_key("'", "'", right_shift_width, true);
    else if (ImGui::Button("SHIFT##shift_right", ImVec2(right_shift_width, key_height)))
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
    if (ImGui::Button(letter_page ? "&123" : "ABC",
                      ImVec2(sym_width, key_height)))
    {

        g_vr_keyboard_page = letter_page ? VrKeyboardPage::Numbers : VrKeyboardPage::Letters;
        g_vr_keyboard_shift = false;
    }
    draw_key(".com", ".com", com_width, true, true);
    draw_key("space", " ", space_width, true);
    draw_key("-", "-", dash_width, true);
    ImGui::SameLine(0.0f, key_gap);
    if (ImGui::Button(symbol_page ? "123" : ":-)", ImVec2(smiley_width, key_height)))
    {

        g_vr_keyboard_page = symbol_page ? VrKeyboardPage::Numbers : VrKeyboardPage::Symbols;
        g_vr_keyboard_shift = false;
    }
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

void browser_view_update(void)
{

    consume_browser_depth_shutdown_request();
    update_background_manga_auto_view();
    update_manga_page_change_wait();
}

void browser_view_draw(ImVec2 size, BrowserRenderSurface surface)
{

    consume_browser_depth_shutdown_request();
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

        if (!pending_url.empty())
        {

            if (cdp_client_navigate(pending_url))
            {

                g_initial_browser_navigation_checked.store(true);
            }
            else
            {

                std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);

                if (g_pending_navigation.empty())
                {

                    g_pending_navigation = std::move(pending_url);
                }
            }
        }
        else if (!g_initial_browser_navigation_checked.load())
        {

            const std::string initial_url = current_url_copy();
            if (initial_url.empty() || initial_url == "about:blank")
            {

                constexpr const char* kDefaultBrowserUrl = "https://duckduckgo.com/";
                if (cdp_client_navigate(kDefaultBrowserUrl))
                {

                    g_initial_browser_navigation_checked.store(true);
                    app_log("browser", "Opened the default homepage on first Browser initialization: %s",
                            kDefaultBrowserUrl);
                }
                else
                {

                    std::lock_guard<std::mutex> lock(g_pending_navigation_mutex);
                    if (g_pending_navigation.empty())
                    {

                        g_pending_navigation = kDefaultBrowserUrl;
                    }
                }
            }
            else
            {

                g_initial_browser_navigation_checked.store(true);
            }
        }
    }

    const std::string current_url = current_url_copy();
    const bool internal_browser_page = is_internal_browser_url(current_url);
    if (page_ready && internal_browser_page)
    {

        g_manga_last_auto_inspected_url.clear();
        g_manga_inspection_retry_url.clear();
        g_manga_inspection_retry_attempts = 0;
        g_manga_open_capture_when_saved = false;
    }
    else if (page_ready && !internal_browser_page)
    {

        maybe_start_manga_page_inspection(current_url);
    }
    bool manga_inspection_has_result = false;
    bool manga_inspection_active = false;
    std::string manga_inspection_page_url;
    std::string manga_inspection_selected_url;
    bool manga_inspection_selected_accepted = false;
    std::size_t manga_inspection_selected_dom_index = 0;
    bool manga_inspection_has_selection = false;
    {

        std::lock_guard<std::mutex> lock(g_manga_inspection_mutex);
        manga_inspection_has_result = g_manga_inspection_has_result;
        manga_inspection_active = g_manga_inspection_in_progress;
        if (manga_inspection_has_result)
        {

            const CdpPageImageInspection& result = g_manga_inspection_result;
            manga_inspection_page_url = result.page_url;
            if (result.selected_index >= 0 &&
                static_cast<std::size_t>(result.selected_index) < result.candidates.size())
            {

                const CdpPageImageCandidate& selected =
                    result.candidates[static_cast<std::size_t>(result.selected_index)];
                manga_inspection_selected_url = selected.selected_src;
                manga_inspection_selected_dom_index = selected.dom_index;
                manga_inspection_selected_accepted = selected.accepted;
                manga_inspection_has_selection = true;
            }
        }
    }

    const bool manga_inspection_result_is_current_page =
        manga_inspection_has_result && manga_inspection_page_url == current_url;
    const bool manga_candidate_available = manga_inspection_result_is_current_page &&
        manga_inspection_has_selection && manga_inspection_selected_accepted &&
        !manga_inspection_selected_url.empty();
    if (manga_inspection_result_is_current_page &&
        !manga_inspection_active && !manga_candidate_available)
    {

        g_manga_open_capture_when_saved = false;
        if (g_manga_last_no_candidate_logged_url != current_url)
        {

            g_manga_last_no_candidate_logged_url = current_url;
            app_log("browser-manga-detect", "No qualifying manga image was found on the current page");
        }
    }
    else if (manga_candidate_available)
    {

        g_manga_last_no_candidate_logged_url.clear();
    }

    if (g_manga_browser_auto_view_enabled && manga_candidate_available &&
        !current_url.empty() && g_manga_last_auto_captured_url != current_url &&
        !g_manga_open_capture_when_saved)
    {

        g_manga_last_auto_captured_url = current_url;
        g_manga_open_capture_when_saved = true;
        app_log("browser-manga-control", "Automatically capturing the next manga page for the reader: %s",
                current_url.c_str());
        start_manga_original_image_capture(manga_inspection_selected_url,
                                           manga_inspection_selected_dom_index);
    }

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
    if (reload_clicked)
    {

        g_manga_last_auto_inspected_url.clear();
        cdp_client_reload();
    }
    ImGui::SameLine();

    bool manga_capture_in_progress_for_toolbar = false;
    {

        std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
        manga_capture_in_progress_for_toolbar = g_manga_capture_in_progress;
    }
    if (manga_candidate_available || g_manga_browser_auto_view_enabled)
    {

        const bool reader_active = g_manga_browser_auto_view_enabled;
        const DepthInstallerSnapshot installer_state = depth_installer_get_snapshot();
        const bool depth_enabled = depth_inference_is_enabled() && installer_state.installed;
        const char* capture_label = manga_capture_in_progress_for_toolbar
            ? "Capturing..." : (reader_active ? "Stop Reader" :
                (depth_enabled ? "Enable Depth" : "View Image"));
        ImGui::BeginDisabled(manga_capture_in_progress_for_toolbar || g_manga_open_capture_when_saved);
        const bool reader_button_clicked = ImGui::Button(capture_label,
            ImVec2(116.0f * vr_toolbar_scale, frame_height));
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
        {

            if (reader_active)
            {

                ImGui::SetTooltip("Stop automatic webpage manga reading. The currently opened image will remain visible.");
            }
            else if (depth_enabled)
            {

                ImGui::SetTooltip("Capture the selected manga image, show it flat, then replace it with the depth-processed 2.5D scene when ready.");
            }
            else if (installer_state.installed)
            {

                ImGui::SetTooltip("Open the selected webpage image in the flat reader. Enable Depth separately to use 2.5D viewing.");
            }
            else if (installer_state.installing)
            {

                ImGui::SetTooltip("Open the selected webpage image in flat mode. Depth Anything V2 is still installing for optional 2.5D viewing.");
            }
            else
            {

                ImGui::SetTooltip("Open the selected webpage image in flat mode. Want 2.5D viewing? Install Depth Anything V2 from the Depth menu.");
            }
        }
        if (reader_button_clicked)
        {

            if (reader_active)
            {

                g_manga_browser_auto_view_enabled = false;
                g_manga_browser_display_image_path.clear();
                g_manga_last_auto_captured_url.clear();
                g_manga_open_capture_when_saved = false;
                g_manga_panel_reinspection_pending = false;
                set_manga_reader_focus_emulation(false);
                g_page_input_focus.store(false);
                clear_manga_page_change_wait("Manga reader was stopped");
                set_local_status("Manga reader stopped. The current image remains open.");
                app_log("browser-manga-control", "Manga auto-view stopped by the user");
            }
            else
            {

                const MediaPlayerState& media_state = media_player_get_state();
                if (media_state.available &&
                    (media_state.loaded || media_state.file_name[0] != '\0' ||
                     media_state.video_texture != 0))
                {

                    media_player_stop();
                }
                image_viewer_close();
                g_manga_browser_auto_view_enabled = true;
                g_page_input_focus.store(true);
                set_manga_reader_focus_emulation(true);
                g_manga_last_auto_captured_url = current_url;
                g_manga_open_capture_when_saved = true;
                begin_manga_page_change_wait();
                start_manga_original_image_capture(manga_inspection_selected_url,
                                                   manga_inspection_selected_dom_index);
                app_log("browser-manga-control", "Browser manga reader enabled for subsequent page navigation");
            }
        }
        ImGui::SameLine();
    }
    const float item_spacing = ImGui::GetStyle().ItemSpacing.x;
    const float bp_indicator_width = ImGui::CalcTextSize("BP: Port unavailable").x + item_spacing;
    const float bookmark_button_width = frame_height + item_spacing;
    const float toolbar_close_width = surface == BrowserRenderSurface::VR ? 0.0f : close_width;
    const float loading_indicator_width = 74.0f * vr_toolbar_scale + item_spacing;
    const float reserved_loading_width = surface == BrowserRenderSurface::VR
        ? loading_indicator_width
        : (cdp_client_is_loading() ? loading_indicator_width : 0.0f);
    const float reserved_width = toolbar_close_width + bp_indicator_width +
        reserved_loading_width + bookmark_button_width + item_spacing;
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

    if (surface == BrowserRenderSurface::VR)
    {

        const ImVec2 loading_position = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(74.0f * vr_toolbar_scale, ImGui::GetTextLineHeight()));
        if (cdp_client_is_loading())
        {

            ImGui::GetWindowDrawList()->AddText(loading_position,
                ImGui::GetColorU32(ImGuiCol_TextDisabled), "Loading...");
        }
        ImGui::SameLine();
    }
    else if (cdp_client_is_loading())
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

    bool manga_capture_in_progress = false;
    bool manga_capture_has_result = false;
    std::string manga_capture_error;
    std::filesystem::path manga_capture_saved_path;
    {

        std::lock_guard<std::mutex> lock(g_manga_capture_mutex);
        manga_capture_in_progress = g_manga_capture_in_progress;
        manga_capture_has_result = g_manga_capture_has_result;
        manga_capture_error = g_manga_capture_error;
        manga_capture_saved_path = g_manga_capture_saved_path;
    }

    if (g_manga_open_capture_when_saved && manga_capture_has_result && !manga_capture_in_progress)
    {

        g_manga_open_capture_when_saved = false;
        if (manga_capture_error.empty() && !manga_capture_saved_path.empty())
        {

            if (image_viewer_open(manga_capture_saved_path))
            {

                app_log("browser-image-capture", "Opened captured manga image in the image viewer: '%ls'",
                        manga_capture_saved_path.c_str());
                mark_manga_page_image_opened(manga_capture_saved_path);
            }
            else
            {

                set_local_status("The manga image was captured, but the existing image viewer could not open it.");
                clear_manga_page_change_wait("captured manga image could not be opened");
            }
        }
        else
        {

            set_local_status(manga_capture_error.empty()
                ? "The manga image capture did not produce a saved file."
                : manga_capture_error);
            clear_manga_page_change_wait("manga image capture failed");
        }
    }

    if (!g_browser_open.load())
    {

        return;
    }

    if (!g_manga_browser_auto_view_enabled &&
        browser_view_vr_manga_reader_owns_current_image())
    {

        g_manga_browser_auto_view_enabled = true;
        g_page_input_focus.store(true);
        set_manga_reader_focus_emulation(true);
        app_log("browser-manga-control", "Restored the active manga reader state from its currently displayed image");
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
