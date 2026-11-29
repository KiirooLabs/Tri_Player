#include "browser/chrome_launcher.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace
{

std::mutex g_mutex;
HANDLE g_process = nullptr;
HANDLE g_job = nullptr;
DWORD g_process_id = 0;
HWND g_return_to_window = nullptr;
std::wstring g_manual_chrome_path;

std::wstring environment_value(const wchar_t* name)
{
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0)
    {
        return {};
    }

    std::wstring value(static_cast<size_t>(required), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required)
    {
        return {};
    }
    value.resize(written);
    return value;
}

bool is_file(const std::wstring& path)
{
    if (path.empty())
    {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring trim_quotes(std::wstring value)
{
    while (!value.empty() && (value.front() == L' ' || value.front() == L'\t'))
    {
        value.erase(value.begin());
    }
    while (!value.empty() && (value.back() == L' ' || value.back() == L'\t'))
    {
        value.pop_back();
    }
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"')
    {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

std::wstring registry_chrome_path(HKEY root, REGSAM view)
{
    HKEY key = nullptr;
    constexpr wchar_t kAppPaths[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\chrome.exe";
    if (RegOpenKeyExW(root, kAppPaths, 0, KEY_QUERY_VALUE | view, &key) != ERROR_SUCCESS)
    {
        return {};
    }

    DWORD type = 0;
    DWORD bytes = 0;
    LONG result = RegQueryValueExW(key, nullptr, nullptr, &type, nullptr, &bytes);
    std::wstring value;
    if (result == ERROR_SUCCESS && bytes >= sizeof(wchar_t) &&
        (type == REG_SZ || type == REG_EXPAND_SZ))
    {
        value.resize(bytes / sizeof(wchar_t));
        result = RegQueryValueExW(key, nullptr, nullptr, &type,
                                  reinterpret_cast<BYTE*>(value.data()), &bytes);
        if (result == ERROR_SUCCESS)
        {
            while (!value.empty() && value.back() == L'\0')
            {
                value.pop_back();
            }
            if (type == REG_EXPAND_SZ)
            {
                const DWORD expanded_size = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
                if (expanded_size > 0)
                {
                    std::wstring expanded(static_cast<size_t>(expanded_size), L'\0');
                    const DWORD expanded_written = ExpandEnvironmentStringsW(
                        value.c_str(), expanded.data(), expanded_size);
                    if (expanded_written > 0 && expanded_written <= expanded_size)
                    {
                        expanded.resize(expanded_written - 1);
                        value = std::move(expanded);
                    }
                }
            }
        }
        else
        {
            value.clear();
        }
    }

    RegCloseKey(key);
    value = trim_quotes(std::move(value));
    return is_file(value) ? value : std::wstring{};
}

std::wstring discover_chrome_path()
{
    const std::wstring registry_paths[] = {
        registry_chrome_path(HKEY_CURRENT_USER, KEY_WOW64_64KEY),
        registry_chrome_path(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY),
        registry_chrome_path(HKEY_CURRENT_USER, KEY_WOW64_32KEY),
        registry_chrome_path(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY)
    };
    for (const std::wstring& path : registry_paths)
    {
        if (!path.empty())
        {
            return path;
        }
    }

    const std::wstring program_files = environment_value(L"ProgramFiles");
    const std::wstring program_files_x86 = environment_value(L"ProgramFiles(x86)");
    const std::wstring local_app_data = environment_value(L"LOCALAPPDATA");
    const std::wstring suffix = L"Google\\Chrome\\Application\\chrome.exe";
    const std::wstring candidates[] = {
        program_files.empty() ? L"" : (program_files + L"\\" + suffix),
        program_files_x86.empty() ? L"" : (program_files_x86 + L"\\" + suffix),
        local_app_data.empty() ? L"" : (local_app_data + L"\\" + suffix)
    };
    for (const std::wstring& path : candidates)
    {
        if (is_file(path))
        {
            return path;
        }
    }
    return {};
}


struct LaunchMonitor
{
    int left = 0;
    int top = 0;
    int width = 1920;
    int height = 1080;
};

LaunchMonitor current_launch_monitor()
{
    LaunchMonitor result;
    // The Browser button is normally clicked in Tri_Player, so use the monitor
    // containing the foreground app window. Fall back to the primary monitor.
    const HWND foreground = GetForegroundWindow();
    const HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor && GetMonitorInfoW(monitor, &info))
    {
        const RECT bounds = info.rcMonitor;
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        if (width > 0 && height > 0)
        {
            result.left = bounds.left;
            result.top = bounds.top;
            result.width = width;
            result.height = height;
        }
    }
    return result;
}

HWND find_chrome_main_window(DWORD process_id)
{
    struct WindowSearch
    {
        DWORD process_id;
        HWND window;
        long long area;
    } search{process_id, nullptr, 0};

    EnumWindows([](HWND window, LPARAM parameter) -> BOOL
    {
        auto* state = reinterpret_cast<WindowSearch*>(parameter);
        DWORD owner_pid = 0;
        GetWindowThreadProcessId(window, &owner_pid);
        if (owner_pid != state->process_id || !IsWindowVisible(window) ||
            GetWindow(window, GW_OWNER) != nullptr)
        {
            return TRUE;
        }

        RECT bounds{};
        if (!GetWindowRect(window, &bounds))
        {
            return TRUE;
        }
        const long long width = std::max<LONG>(0, bounds.right - bounds.left);
        const long long height = std::max<LONG>(0, bounds.bottom - bounds.top);
        const long long area = width * height;
        if (area > state->area)
        {
            state->area = area;
            state->window = window;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));

    return search.window;
}

bool process_is_running_locked()
{
    return g_process && WaitForSingleObject(g_process, 0) == WAIT_TIMEOUT;
}

void close_process_handles_locked(bool terminate)
{
    if (terminate && g_job)
    {
        TerminateJobObject(g_job, 0);
    }
    if (g_process)
    {
        if (terminate)
        {
            WaitForSingleObject(g_process, 3000);
        }
        CloseHandle(g_process);
        g_process = nullptr;
    }
    if (g_job)
    {
        CloseHandle(g_job); // KILL_ON_JOB_CLOSE is the final cleanup guarantee.
        g_job = nullptr;
    }
    g_process_id = 0;
    g_return_to_window = nullptr;
}

} // namespace

std::wstring chrome_launcher_get_profile_directory(void)
{
    const std::wstring local_app_data = environment_value(L"LOCALAPPDATA");
    if (local_app_data.empty())
    {
        return {};
    }
    return (std::filesystem::path(local_app_data) / L"Tri_Player" /
            L"TriPlayerChromeProfile").wstring();
}

std::wstring chrome_launcher_get_chrome_path(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_manual_chrome_path.empty() && is_file(g_manual_chrome_path))
    {
        return g_manual_chrome_path;
    }
    return discover_chrome_path();
}

bool chrome_launcher_start(std::wstring& error)
{
    std::lock_guard<std::mutex> lock(g_mutex);

    if (process_is_running_locked())
    {
        return true;
    }
    if (g_process || g_job)
    {
        close_process_handles_locked(false);
    }

    // Remember the foreground application (normally Tri_Player) so it can
    // regain focus after Chrome has completed its DevTools startup.
    g_return_to_window = GetForegroundWindow();
    if (g_return_to_window && IsWindow(g_return_to_window))
    {
        // Grant this process foreground permission before launching Chrome, so
        // it can reliably return focus after Chrome finishes initializing.
        AllowSetForegroundWindow(GetCurrentProcessId());
    }

    std::wstring chrome_path = !g_manual_chrome_path.empty() && is_file(g_manual_chrome_path)
        ? g_manual_chrome_path : discover_chrome_path();
    if (chrome_path.empty())
    {
        error = L"Google Chrome was not found. Choose chrome.exe to continue.";
        return false;
    }

    const std::wstring profile_directory = chrome_launcher_get_profile_directory();
    if (profile_directory.empty())
    {
        error = L"Could not locate the Windows Local AppData folder.";
        return false;
    }

    std::error_code filesystem_error;
    std::filesystem::create_directories(profile_directory, filesystem_error);
    if (filesystem_error)
    {
        error = L"Could not create Tri_Player's dedicated Chrome profile folder.";
        return false;
    }

    // A previous crash can leave this discovery file behind. Chrome rewrites it
    // when its newly selected debugging port is ready.
    std::filesystem::remove(std::filesystem::path(profile_directory) / L"DevToolsActivePort",
                            filesystem_error);

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job)
    {
        error = L"Could not create a Windows process Job object for Chrome.";
        return false;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits)))
    {
        CloseHandle(job);
        error = L"Could not configure Chrome process cleanup.";
        return false;
    }

    const LaunchMonitor monitor = current_launch_monitor();
    std::wstring command_line = L"\"" + chrome_path + L"\"";
    command_line += L" --user-data-dir=\"" + profile_directory + L"\"";
    command_line += L" --remote-debugging-address=127.0.0.1";
    command_line += L" --remote-debugging-port=0";
    command_line += L" --window-position=" + std::to_wstring(monitor.left) + L"," +
                    std::to_wstring(monitor.top);
    command_line += L" --window-size=" + std::to_wstring(monitor.width) + L"," +
                    std::to_wstring(monitor.height);
    // This is a dedicated capture browser. Avoid background timer and occlusion
    // throttling while its native window is minimized behind the Tri_Player UI.
    command_line += L" --disable-background-timer-throttling";
    command_line += L" --disable-renderer-backgrounding";
    command_line += L" --disable-backgrounding-occluded-windows";
    command_line += L" --disable-features=CalculateNativeWinOcclusion";
    command_line += L" --no-first-run --no-default-browser-check --new-window about:blank";

    const std::wstring working_directory =
        std::filesystem::path(chrome_path).parent_path().wstring();

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    // Keep Chrome visible and fully rendered. Tri_Player is returned to the
    // foreground after the DevTools page has attached, rather than minimizing
    // Chrome (which can interrupt page rendering and browser input).
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION process_info{};
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');

    const BOOL created = CreateProcessW(
        chrome_path.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, nullptr,
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup, &process_info);
    if (!created)
    {
        const DWORD code = GetLastError();
        CloseHandle(job);
        error = L"Chrome could not be launched (Windows error " + std::to_wstring(code) + L").";
        return false;
    }

    if (!AssignProcessToJobObject(job, process_info.hProcess))
    {
        const DWORD code = GetLastError();
        TerminateProcess(process_info.hProcess, code);
        WaitForSingleObject(process_info.hProcess, 3000);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        CloseHandle(job);
        error = L"Chrome started, but Tri_Player could not take ownership of its process (Windows error " +
                std::to_wstring(code) + L").";
        return false;
    }

    if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1))
    {
        const DWORD code = GetLastError();
        TerminateJobObject(job, code);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        CloseHandle(job);
        error = L"Chrome could not be started (Windows error " + std::to_wstring(code) + L").";
        return false;
    }

    CloseHandle(process_info.hThread);
    g_process = process_info.hProcess;
    g_job = job;
    g_process_id = process_info.dwProcessId;
    return true;
}

void chrome_launcher_shutdown(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    close_process_handles_locked(true);
}

bool chrome_launcher_is_running(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return process_is_running_locked();
}

bool chrome_launcher_has_main_window(void)
{
    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return false;
        }
        process_id = g_process_id;
    }

    return process_id != 0 && find_chrome_main_window(process_id) != nullptr;
}

void* chrome_launcher_get_main_window_handle(void)
{
    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return nullptr;
        }
        process_id = g_process_id;
    }

    return process_id != 0 ? static_cast<void*>(find_chrome_main_window(process_id)) : nullptr;
}

void chrome_launcher_return_to_app(void)
{
    HWND app_window = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        app_window = g_return_to_window;
    }

    if (app_window && IsWindow(app_window))
    {
        if (IsIconic(app_window))
        {
            ShowWindow(app_window, SW_RESTORE);
        }
        BringWindowToTop(app_window);
        SetForegroundWindow(app_window);
    }
}

bool chrome_launcher_resize_for_page_viewport(int target_css_width, int target_css_height,
                                              int current_css_width, int current_css_height,
                                              double device_scale_factor)
{
    if (target_css_width <= 0 || target_css_height <= 0 ||
        current_css_width <= 0 || current_css_height <= 0 ||
        !std::isfinite(device_scale_factor) || device_scale_factor <= 0.1 ||
        device_scale_factor > 8.0)
    {
        return false;
    }

    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return false;
        }
        process_id = g_process_id;
    }

    const HWND chrome_window = find_chrome_main_window(process_id);
    if (!chrome_window)
    {
        return false;
    }

    RECT current_bounds{};
    if (!GetWindowRect(chrome_window, &current_bounds))
    {
        return false;
    }

    const int current_outer_width = current_bounds.right - current_bounds.left;
    const int current_outer_height = current_bounds.bottom - current_bounds.top;
    if (current_outer_width <= 0 || current_outer_height <= 0)
    {
        return false;
    }

    // Resize by the measured difference between the desired and current page
    // viewport, not by assigning the panel size to the outer Chrome window.
    // This preserves the space Chrome needs for its title bar, tabs and toolbar.
    const int delta_width = static_cast<int>(std::lround(
        static_cast<double>(target_css_width - current_css_width) * device_scale_factor));
    const int delta_height = static_cast<int>(std::lround(
        static_cast<double>(target_css_height - current_css_height) * device_scale_factor));

    if (std::abs(delta_width) <= 1 && std::abs(delta_height) <= 1)
    {
        return true;
    }

    int target_outer_width = std::max(320, current_outer_width + delta_width);
    int target_outer_height = std::max(240, current_outer_height + delta_height);

    // Never size beyond the work area of the monitor hosting Chrome. The panel
    // normally sits inside this monitor, but this also protects unusual layouts.
    const HMONITOR monitor = MonitorFromWindow(chrome_window, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitor_info{};
    monitor_info.cbSize = sizeof(monitor_info);
    if (monitor && GetMonitorInfoW(monitor, &monitor_info))
    {
        const int work_width = monitor_info.rcWork.right - monitor_info.rcWork.left;
        const int work_height = monitor_info.rcWork.bottom - monitor_info.rcWork.top;
        if (work_width > 0)
        {
            target_outer_width = std::min(target_outer_width, work_width);
        }
        if (work_height > 0)
        {
            target_outer_height = std::min(target_outer_height, work_height);
        }
    }

    if (target_outer_width == current_outer_width &&
        target_outer_height == current_outer_height)
    {
        return true;
    }

    return SetWindowPos(chrome_window, nullptr, 0, 0,
                        target_outer_width, target_outer_height,
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

void chrome_launcher_clear_taskbar_attention(void)
{
    // Chrome may request attention after opening a page while Tri_Player is
    // intentionally the foreground window. Clear that flash state periodically
    // so Windows 11 auto-hide is not held open by the inactive Chrome taskbar tab.
    static std::chrono::steady_clock::time_point last_clear{};
    const auto now = std::chrono::steady_clock::now();
    if (last_clear.time_since_epoch().count() != 0 &&
        now - last_clear < std::chrono::milliseconds(250))
    {
        return;
    }
    last_clear = now;

    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return;
        }
        process_id = g_process_id;
    }

    if (process_id == 0)
    {
        return;
    }

    const HWND chrome_window = find_chrome_main_window(process_id);
    if (!chrome_window || !IsWindow(chrome_window))
    {
        return;
    }

    FLASHWINFO flash_info{};
    flash_info.cbSize = sizeof(flash_info);
    flash_info.hwnd = chrome_window;
    flash_info.dwFlags = FLASHW_STOP;
    flash_info.uCount = 0;
    flash_info.dwTimeout = 0;
    FlashWindowEx(&flash_info);
}

void chrome_launcher_position_behind(void* owner_window_handle, bool match_owner_size)
{
    const HWND owner_window = static_cast<HWND>(owner_window_handle);
    if (!owner_window || !IsWindow(owner_window))
    {
        return;
    }

    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return;
        }
        process_id = g_process_id;
    }

    const HWND chrome_window = find_chrome_main_window(process_id);
    if (!chrome_window || chrome_window == owner_window)
    {
        return;
    }

    // The toolbar's explicit "Chrome" action is allowed to bring Chrome to
    // the foreground for debugging/extension management. Do not immediately
    // push it back behind Tri_Player while the user is interacting with it.
    const HWND foreground = GetForegroundWindow();
    if (foreground && GetAncestor(foreground, GA_ROOTOWNER) == chrome_window)
    {
        return;
    }

    RECT owner_bounds{};
    if (!GetWindowRect(owner_window, &owner_bounds))
    {
        return;
    }

    const int owner_width = std::max(1L, owner_bounds.right - owner_bounds.left);
    const int owner_height = std::max(1L, owner_bounds.bottom - owner_bounds.top);
    RECT chrome_bounds{};
    const bool have_chrome_bounds = GetWindowRect(chrome_window, &chrome_bounds) != FALSE;
    const bool position_matches = have_chrome_bounds &&
        chrome_bounds.left == owner_bounds.left &&
        chrome_bounds.top == owner_bounds.top;
    const bool size_matches = !match_owner_size || (have_chrome_bounds &&
        chrome_bounds.right - chrome_bounds.left == owner_width &&
        chrome_bounds.bottom - chrome_bounds.top == owner_height);
    const bool directly_behind = GetWindow(chrome_window, GW_HWNDPREV) == owner_window;
    if (position_matches && size_matches && directly_behind)
    {
        return;
    }

    // SetWindowPos places Chrome immediately after (behind) Tri_Player in the
    // top-level Z order and moves it to the app's current monitor/desktop position.
    // In immersive website fullscreen, also make its native fullscreen bounds
    // match Tri_Player's monitor-sized rectangle. In normal mode, preserve the
    // size established by the CDP page-viewport matcher.
    // SWP_ASYNCWINDOWPOS avoids blocking the render thread on Chrome's UI thread.
    static HWND last_owner = nullptr;
    static HWND last_chrome = nullptr;
    static LONG last_requested_x = 0;
    static LONG last_requested_y = 0;
    static int last_requested_width = 0;
    static int last_requested_height = 0;
    static bool last_matched_size = false;
    static std::chrono::steady_clock::time_point last_request_time{};
    const auto now = std::chrono::steady_clock::now();
    const bool same_request = last_owner == owner_window &&
        last_chrome == chrome_window &&
        last_requested_x == owner_bounds.left &&
        last_requested_y == owner_bounds.top &&
        last_matched_size == match_owner_size &&
        (!match_owner_size || (last_requested_width == owner_width &&
                               last_requested_height == owner_height));
    if (same_request && last_request_time.time_since_epoch().count() != 0 &&
        now - last_request_time < std::chrono::milliseconds(150))
    {
        return;
    }

    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
    if (!match_owner_size)
    {
        flags |= SWP_NOSIZE;
    }
    if (SetWindowPos(chrome_window, owner_window,
                     owner_bounds.left, owner_bounds.top,
                     match_owner_size ? owner_width : 0,
                     match_owner_size ? owner_height : 0, flags))
    {
        last_owner = owner_window;
        last_chrome = chrome_window;
        last_requested_x = owner_bounds.left;
        last_requested_y = owner_bounds.top;
        last_requested_width = owner_width;
        last_requested_height = owner_height;
        last_matched_size = match_owner_size;
        last_request_time = now;
    }
}

void chrome_launcher_bring_to_front(void)
{
    DWORD process_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!process_is_running_locked())
        {
            return;
        }
        process_id = g_process_id;
    }

    struct WindowSearch
    {
        DWORD process_id;
        HWND window;
    } search{process_id, nullptr};

    EnumWindows([](HWND window, LPARAM parameter) -> BOOL
    {
        auto* search_state = reinterpret_cast<WindowSearch*>(parameter);
        DWORD owner_pid = 0;
        GetWindowThreadProcessId(window, &owner_pid);
        if (owner_pid == search_state->process_id && IsWindowVisible(window))
        {
            search_state->window = window;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));

    if (search.window)
    {
        ShowWindow(search.window, SW_RESTORE);
        SetForegroundWindow(search.window);
    }
}

bool chrome_launcher_browse_for_path(void)
{
    wchar_t selected_path[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = L"Google Chrome (chrome.exe)\0chrome.exe\0Executable files (*.exe)\0*.exe\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = selected_path;
    dialog.nMaxFile = static_cast<DWORD>(std::size(selected_path));
    dialog.lpstrTitle = L"Locate Google Chrome";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetOpenFileNameW(&dialog))
    {
        return false;
    }

    std::wstring path(selected_path);
    if (!is_file(path))
    {
        return false;
    }

    const std::wstring filename = std::filesystem::path(path).filename().wstring();
    if (_wcsicmp(filename.c_str(), L"chrome.exe") != 0)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_manual_chrome_path = std::move(path);
    return true;
}
