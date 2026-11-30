/*
 * Tri_Player - Main-application side of the SteamVR keyboard bridge.
 *
 * Starts and communicates with the separate OpenVR keyboard helper process,
 * queues keyboard requests, and collects live text updates, completed input,
 * warnings, and errors for the Browser UI.
 *
 * Notes:
 * - Communication is asynchronous so the UI does not wait for SteamVR to
 *   open, update, or close its keyboard.
 * - Keep the request/response format synchronized with the helper executable.
 */
#include "browser/steamvr_keyboard_client.h"

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace steamvr_keyboard
{
    namespace
    {
        constexpr uint32_t kMaxRequestBytes = 4096;
        constexpr uint32_t kMaxResponseBytes = 8192;

        constexpr DWORD kHelperShutdownWaitMs = 1800;

        constexpr uint32_t kResponseReady = 0;
        constexpr uint32_t kResponseAccepted = 1;
        constexpr uint32_t kResponseError = 2;
        constexpr uint32_t kResponseCancelled = 3;
        constexpr uint32_t kResponseTextChanged = 4;
        constexpr uint32_t kResponseWarning = 5;

        std::mutex g_mutex;
        std::condition_variable g_condition;

        struct QueuedRequest
        {

            std::string initial_text;
            
            bool has_anchor = false;
            
            KeyboardAnchor anchor{};
            
            bool multiline = false;
            bool password = false;
            
            std::uint32_t selection_start_utf8 = 0;
            std::uint32_t selection_end_utf8 = 0;
        };

        struct QueuedTextState
        {

            std::string text;
            std::uint32_t caret_utf8_bytes = 0;
        };

        std::deque<QueuedRequest> g_requests;
        std::deque<QueuedTextState> g_results;
        std::deque<std::string> g_errors;
        std::deque<std::string> g_warnings;
        std::string g_latest_update;
        std::uint32_t g_latest_update_caret = 0;
        
        bool g_update_available = false;
        
        std::thread g_worker;
        
        bool g_worker_started = false;
        bool g_stopping = false;
        bool g_request_outstanding = false;

        HANDLE g_worker_input = nullptr;
        HANDLE g_shutdown_process = nullptr;

        bool write_all(HANDLE pipe, const void* data, DWORD bytes)
        {

            const auto* cursor = static_cast<const uint8_t*>(data);
            DWORD remaining = bytes;
            
            while (remaining > 0)
            {

                DWORD written = 0;
                
                if (!WriteFile(pipe, cursor, remaining, &written, nullptr) || written == 0)
                {

                    return false;
                }

                cursor += written;
                remaining -= written;
            }

            return true;
        }

        bool read_all(HANDLE pipe, void* data, DWORD bytes)
        {

            auto* cursor = static_cast<uint8_t*>(data);
            DWORD remaining = bytes;
            
            while (remaining > 0)
            {

                DWORD received = 0;
                
                if (!ReadFile(pipe, cursor, remaining, &received, nullptr) || received == 0)
                {

                    return false;
                }

                cursor += received;
                remaining -= received;
            }

            return true;
        }

        bool read_response(HANDLE pipe, uint32_t& status, std::string& payload)
        {

            uint32_t payload_size = 0;
            
            if (!read_all(pipe, &status, sizeof(status)) ||
                !read_all(pipe, &payload_size, sizeof(payload_size)))
            {

                return false;
            }

            if (payload_size > kMaxResponseBytes)
            {

                return false;
            }

            payload.assign(payload_size, '\0');
            
            return payload_size == 0 || read_all(pipe, payload.data(), payload_size);
        }

        bool decode_text_state(const std::string& payload, QueuedTextState& state)
        {

            if (payload.size() < sizeof(std::uint32_t))
            {

                return false;
            }
            
            std::memcpy(&state.caret_utf8_bytes, payload.data(), sizeof(state.caret_utf8_bytes));
            state.text.assign(payload.data() + sizeof(std::uint32_t),
                            payload.size() - sizeof(std::uint32_t));
            state.caret_utf8_bytes = std::min<std::uint32_t>(
                state.caret_utf8_bytes, static_cast<std::uint32_t>(state.text.size()));
            return true;
        }

        void record_error(const std::string& message)
        {

            std::lock_guard<std::mutex> lock(g_mutex);
            
            g_request_outstanding = false;
            g_latest_update.clear();
            g_update_available = false;
            g_errors.push_back(message);
        }

        void record_warning(const std::string& message)
        {

            std::lock_guard<std::mutex> lock(g_mutex);
            
            g_warnings.push_back(message);
        }

        void finish_request(void)
        {

            std::lock_guard<std::mutex> lock(g_mutex);
            
            g_request_outstanding = false;
            g_latest_update.clear();
            g_update_available = false;
        }

        bool launch_helper(HANDLE& input, HANDLE& output, HANDLE& process,
                        std::string& error)
        {
            
            wchar_t application_path[32768] = {};
            const DWORD path_length = GetModuleFileNameW(
                nullptr, application_path, static_cast<DWORD>(std::size(application_path)));
            if (path_length == 0 || path_length >= std::size(application_path))
            {

                error = "Could not locate the Tri_Player executable for the SteamVR keyboard helper.";
                return false;
            }

            const std::filesystem::path app_path(application_path);
            const std::filesystem::path helper_path =
                app_path.parent_path() / L"Tri_Player_SteamVR_Keyboard.exe";
            std::error_code file_error;
            
            if (!std::filesystem::is_regular_file(helper_path, file_error))
            {

                error = "SteamVR keyboard helper was not found beside Tri_Player. Rebuild the desktop target so the helper is copied next to the app.";
                
                return false;
            }

            SECURITY_ATTRIBUTES security{};
            
            security.nLength = sizeof(security);
            security.bInheritHandle = TRUE;

            HANDLE child_input = nullptr;
            HANDLE parent_input = nullptr;
            HANDLE parent_output = nullptr;
            HANDLE child_output = nullptr;
            HANDLE null_error = INVALID_HANDLE_VALUE;
            
            PROCESS_INFORMATION process_info{};

            auto cleanup = [&]()
            {

                if (child_input) CloseHandle(child_input);
                if (parent_input) CloseHandle(parent_input);
                if (parent_output) CloseHandle(parent_output);
                if (child_output) CloseHandle(child_output);
                if (null_error != INVALID_HANDLE_VALUE) CloseHandle(null_error);
                if (process_info.hThread) CloseHandle(process_info.hThread);
                if (process_info.hProcess) CloseHandle(process_info.hProcess);
            };

            if (!CreatePipe(&child_input, &parent_input, &security, 0) ||
                !SetHandleInformation(parent_input, HANDLE_FLAG_INHERIT, 0) ||
                !CreatePipe(&parent_output, &child_output, &security, 0) ||
                !SetHandleInformation(parent_output, HANDLE_FLAG_INHERIT, 0))
            {

                error = "Could not create the SteamVR keyboard helper communication pipes.";
                
                cleanup();
                
                return false;
            }

            null_error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE,
                                    &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (null_error == INVALID_HANDLE_VALUE)
            {
                
                error = "Could not prepare the SteamVR keyboard helper process.";
                
                cleanup();
                
                return false;
            }

            STARTUPINFOW startup{};

            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            startup.wShowWindow = SW_HIDE;
            startup.hStdInput = child_input;
            startup.hStdOutput = child_output;
            startup.hStdError = null_error;

            std::wstring command_line = L"\"" + helper_path.wstring() + L"\"";
            std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
            
            mutable_command.push_back(L'\0');

            if (!CreateProcessW(helper_path.c_str(), mutable_command.data(), nullptr, nullptr,
                                TRUE, CREATE_NO_WINDOW, nullptr, app_path.parent_path().c_str(),
                                &startup, &process_info))
            {
                
                error = "Could not start the SteamVR keyboard helper (Windows error " +
                    std::to_string(GetLastError()) + ").";
                cleanup();
                
                return false;
            }

            CloseHandle(child_input);
            child_input = nullptr;
            CloseHandle(child_output);
            child_output = nullptr;
            CloseHandle(null_error);
            null_error = INVALID_HANDLE_VALUE;
            CloseHandle(process_info.hThread);
            process_info.hThread = nullptr;

            input = parent_input;
            output = parent_output;
            process = process_info.hProcess;
            
            parent_input = nullptr;
            parent_output = nullptr;
            process_info.hProcess = nullptr;

            HANDLE shutdown_copy = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(),
                                &shutdown_copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
            {

                error = "Could not track the SteamVR keyboard helper process.";
                
                CloseHandle(input);
                CloseHandle(output);
                CloseHandle(process);
                
                input = output = process = nullptr;
                
                return false;
            }

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                
                if (g_stopping)
                {

                    CloseHandle(input);
                    CloseHandle(output);
                    CloseHandle(process);
                    CloseHandle(shutdown_copy);
                    
                    input = output = process = nullptr;
                    
                    return false;
                }

                g_worker_input = input;
                g_shutdown_process = shutdown_copy;
            }

            return true;
        }

        void release_helper(HANDLE& input, HANDLE& output, HANDLE& process)
        {

            bool close_input = false;
            {

                std::lock_guard<std::mutex> lock(g_mutex);
                
                if (g_worker_input == input)
                {

                    g_worker_input = nullptr;
                    close_input = true;
                }

                if (g_shutdown_process)
                {

                    CloseHandle(g_shutdown_process);
                    g_shutdown_process = nullptr;
                }
            }

            if (close_input && input) CloseHandle(input);
            if (output) CloseHandle(output);
            
            if (process)
            {

                WaitForSingleObject(process, 250);
                CloseHandle(process);
            }

            input = output = process = nullptr;
        }

        void worker_main()
        {

            HANDLE input = nullptr;
            HANDLE output = nullptr;
            HANDLE process = nullptr;
            
            bool helper_ready = false;

            for (;;)
            {

                QueuedRequest request;
                {

                    std::unique_lock<std::mutex> lock(g_mutex);
                    
                    g_condition.wait(lock, [] { return g_stopping || !g_requests.empty(); });
                    
                    if (g_stopping)
                    {

                        break;
                    }

                    request = std::move(g_requests.front());
                    g_requests.pop_front();
                }

                if (!helper_ready)
                {

                    std::string launch_error;
                    
                    if (!launch_helper(input, output, process, launch_error))
                    {

                        if (!launch_error.empty()) record_error(launch_error);
                        else finish_request();
                        
                        continue;
                    }

                    uint32_t startup_status = kResponseError;
                    std::string startup_message;
                    
                    if (!read_response(output, startup_status, startup_message) ||
                        startup_status != kResponseReady)
                    {

                        std::string message = startup_message.empty()
                            ? "SteamVR could not initialize the OpenVR keyboard helper. Make sure SteamVR is running and a headset is connected."
                            : "SteamVR keyboard initialization failed: " + startup_message;
                        release_helper(input, output, process);
                        
                        helper_ready = false;
                        
                        record_error(message);
                        
                        continue;
                    }

                    helper_ready = true;
                    
                    if (!startup_message.empty())
                    {

                        record_warning(startup_message);
                    }
                }

                const uint32_t has_anchor = request.has_anchor ? 1u : 0u;
                const uint32_t multiline = request.multiline ? 1u : 0u;
                const uint32_t password = request.password ? 1u : 0u;
                const uint32_t selection_start = request.selection_start_utf8;
                const uint32_t selection_end = request.selection_end_utf8;
                const uint32_t request_size = static_cast<uint32_t>(request.initial_text.size());
                
                if (request_size > kMaxRequestBytes ||
                    !write_all(input, &has_anchor, sizeof(has_anchor)) ||
                    (has_anchor != 0 && !write_all(input, &request.anchor, sizeof(request.anchor))) ||
                    !write_all(input, &multiline, sizeof(multiline)) ||
                    !write_all(input, &password, sizeof(password)) ||
                    !write_all(input, &selection_start, sizeof(selection_start)) ||
                    !write_all(input, &selection_end, sizeof(selection_end)) ||
                    !write_all(input, &request_size, sizeof(request_size)) ||
                    (request_size > 0 && !write_all(input, request.initial_text.data(), request_size)))
                {

                    release_helper(input, output, process);
                    helper_ready = false;
                    
                    record_error("The SteamVR keyboard helper disconnected before opening the keyboard.");
                    
                    continue;
                }

                for (;;)
                {

                    uint32_t response_status = kResponseError;
                    std::string response_text;
                    
                    if (!read_response(output, response_status, response_text))
                    {
                        
                        bool stopping = false;
                        {

                            std::lock_guard<std::mutex> lock(g_mutex);
                            stopping = g_stopping;
                        }

                        release_helper(input, output, process);
                        helper_ready = false;
                        
                        if (!stopping)
                        {

                            record_error("The SteamVR keyboard helper stopped while waiting for text input.");
                        }

                        break;
                    }

                    if (response_status == kResponseWarning)
                    {

                        record_warning(response_text.empty()
                            ? "SteamVR reported a keyboard overlay warning."
                            : response_text);
                        continue;
                    }

                    if (response_status == kResponseTextChanged)
                    {

                        QueuedTextState update;
                        
                        if (!decode_text_state(response_text, update))
                        {

                            record_error("SteamVR returned a malformed keyboard text update.");
                            break;
                        }

                        std::lock_guard<std::mutex> lock(g_mutex);
                        
                        g_latest_update = std::move(update.text);
                        g_latest_update_caret = update.caret_utf8_bytes;
                        g_update_available = true;
                        
                        continue;
                    }

                    if (response_status == kResponseAccepted)
                    {

                        QueuedTextState accepted;
                        
                        if (!decode_text_state(response_text, accepted))
                        {

                            record_error("SteamVR returned a malformed completed keyboard entry.");
                            break;
                        }

                        std::lock_guard<std::mutex> lock(g_mutex);
                        
                        g_request_outstanding = false;
                        g_update_available = false;
                        g_latest_update.clear();
                        g_results.push_back(std::move(accepted));
                    }
                    else if (response_status == kResponseCancelled)
                    {

                        finish_request();
                    }
                    else
                    {

                        record_error(response_text.empty()
                            ? "SteamVR rejected the virtual keyboard request."
                            : "SteamVR keyboard error: " + response_text);
                    }

                    break;
                }
            }

            release_helper(input, output, process);
        }
    }

    bool request(const std::string& initial_text, const KeyboardAnchor* anchor,
                bool multiline, bool password,
                std::uint32_t selection_start_utf8,
                std::uint32_t selection_end_utf8)
    {

        if (initial_text.size() > kMaxRequestBytes)
        {

            return false;
        }

        std::lock_guard<std::mutex> lock(g_mutex);
        
        if (g_stopping)
        {

            return false;
        }

        if (g_request_outstanding)
        {

            return true;
        }

        g_request_outstanding = true;
        g_latest_update.clear();
        g_update_available = false;
        
        QueuedRequest queued;
        queued.initial_text = initial_text;
        
        if (anchor)
        {

            queued.has_anchor = true;
            queued.anchor = *anchor;
        }

        queued.multiline = multiline;
        queued.password = password;
        queued.selection_start_utf8 = std::min<std::uint32_t>(
            selection_start_utf8, static_cast<std::uint32_t>(initial_text.size()));
        queued.selection_end_utf8 = std::min<std::uint32_t>(
            selection_end_utf8, static_cast<std::uint32_t>(initial_text.size()));
        g_requests.push_back(std::move(queued));
        if (!g_worker_started)
        {

            g_worker_started = true;
            
            try
            {

                g_worker = std::thread(worker_main);
            }
            catch (...)
            {

                g_worker_started = false;
                g_request_outstanding = false;
                g_requests.clear();
                g_errors.push_back("Could not start the SteamVR keyboard helper worker thread.");
                
                return false;
            }
        }

        g_condition.notify_one();
        return true;
    }

    bool take_update(std::string& text, std::uint32_t* caret_utf8_bytes)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        
        if (!g_update_available)
        {

            return false;
        }

        text = std::move(g_latest_update);
        
        if (caret_utf8_bytes)
        {

            *caret_utf8_bytes = g_latest_update_caret;
        }

        g_latest_update.clear();
        g_update_available = false;
        
        return true;
    }

    bool take_result(std::string& text, std::uint32_t* caret_utf8_bytes)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        
        if (g_results.empty())
        {

            return false;
        }

        QueuedTextState result = std::move(g_results.front());
        g_results.pop_front();
        text = std::move(result.text);
        
        if (caret_utf8_bytes)
        {

            *caret_utf8_bytes = result.caret_utf8_bytes;
        }

        return true;
    }

    bool take_error(std::string& error)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        
        if (g_errors.empty())
        {

            return false;
        }
        
        error = std::move(g_errors.front());
        
        g_errors.pop_front();
        
        return true;
    }

    bool take_warning(std::string& warning)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        
        if (g_warnings.empty())
        {

            return false;
        }
        
        warning = std::move(g_warnings.front());
        
        g_warnings.pop_front();
        
        return true;
    }

    void shutdown()
    {

        HANDLE process_to_wait = nullptr;
        {

            std::lock_guard<std::mutex> lock(g_mutex);
            
            if (!g_worker_started)
            {

                g_stopping = true;
                return;
            }

            g_stopping = true;
            
            if (g_worker_input)
            {

                CloseHandle(g_worker_input);
                g_worker_input = nullptr;
            }
            
            if (g_shutdown_process)
            {

                DuplicateHandle(GetCurrentProcess(), g_shutdown_process,
                                GetCurrentProcess(), &process_to_wait,
                                0, FALSE, DUPLICATE_SAME_ACCESS);
            }
        }

        g_condition.notify_all();

        if (process_to_wait)
        {

            const DWORD wait_result = WaitForSingleObject(process_to_wait, kHelperShutdownWaitMs);
            
            if (wait_result == WAIT_TIMEOUT)
            {

                TerminateProcess(process_to_wait, 0);
                WaitForSingleObject(process_to_wait, 500);
            }

            CloseHandle(process_to_wait);
        }

        if (g_worker.joinable())
        {

            CancelSynchronousIo(static_cast<HANDLE>(g_worker.native_handle()));
            g_worker.join();
        }

        g_worker_started = false;
    }
}
