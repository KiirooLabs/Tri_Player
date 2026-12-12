/*
 * ai/depth_installer.cpp - Isolated Depth Anything V2 runtime installer.
 *
 * Downloads are performed outside the render thread. The PowerShell installer
 * verifies the uv archive and model checkpoint before publishing an install
 * manifest. A process job ensures the installer and its child tools are stopped
 * if Tri_Player shuts down while installation is still active.
 */
#include "ai/depth_installer.h"
#include "core/log.h"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

    std::mutex g_mutex;
    std::thread g_worker;
    DepthInstallerSnapshot g_state;
    bool g_state_initialized = false;
    bool g_stop_requested = false;
    HANDLE g_process = nullptr;
    HANDLE g_job = nullptr;

    constexpr const char* kModelSha256 = "3152477ce0d8d6978d76b995120de97cb5b928701fd0f817769f59e249a16b70";

    std::filesystem::path local_app_data_path()
    {

        DWORD required = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
        if (required == 0)
        {

            return {};
        }

        std::wstring value(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), required);
        if (length == 0 || length >= required)
        {

            return {};
        }

        value.resize(length);
        return std::filesystem::path(value);
    }

    std::filesystem::path module_directory()
    {

        std::vector<wchar_t> buffer(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                                static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size())
        {

            return {};
        }

        return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path();
    }

    bool manifest_is_valid(const std::filesystem::path& install_root)
    {

        if (!std::filesystem::exists(install_root / L".venv" / L"Scripts" / L"python.exe") ||
            !std::filesystem::exists(install_root / L"model" / L"model.safetensors") ||
            !std::filesystem::exists(install_root / L"requirements.lock"))
        {

            return false;
        }

        std::ifstream file(install_root / L"install_manifest.json", std::ios::binary);
        if (!file)
        {

            return false;
        }

        const std::string content((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
        return content.find(kModelSha256) != std::string::npos &&
               content.find("depth-anything/Depth-Anything-V2-Small-hf") != std::string::npos &&
               content.find("inference_test_passed\": true") != std::string::npos &&
               content.find("dependency_lock_sha256") != std::string::npos &&
               content.find("uv_version") != std::string::npos;
    }

    std::wstring quote_argument(const std::wstring& value)
    {

        return L"\"" + value + L"\"";
    }

    void set_state(const DepthInstallerSnapshot& state)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = state;
        g_state_initialized = true;
    }

    void read_status_file(const std::filesystem::path& status_path)
    {

        std::ifstream file(status_path, std::ios::binary);
        if (!file)
        {

            return;
        }

        std::string content((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
        const size_t newline = content.find('\n');
        if (newline == std::string::npos)
        {

            return;
        }

        int progress = 0;
        try
        {

            progress = std::stoi(content.substr(0, newline));
        }
        catch (...)
        {

            return;
        }

        const size_t message_start = newline + 1;
        const size_t message_end = content.find_first_of("\r\n", message_start);
        std::string message = content.substr(message_start,
            message_end == std::string::npos ? std::string::npos : message_end - message_start);

        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.progress_percent = progress < 0 ? 0 : (progress > 100 ? 100 : progress);
        g_state.message = std::move(message);
        if (progress < 0)
        {

            g_state.failed = true;
        }
    }

    std::string read_log_tail(const std::filesystem::path& path)
    {

        std::ifstream file(path, std::ios::binary);
        if (!file)
        {

            return {};
        }

        file.seekg(0, std::ios::end);
        const std::streamoff length = file.tellg();
        const std::streamoff start = length > 4096 ? length - 4096 : 0;
        file.seekg(start, std::ios::beg);
        std::string content((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
        if (content.size() > 1400)
        {

            content.erase(0, content.size() - 1400);
        }

        return content;
    }

    void installer_worker_main()
    {

        const std::filesystem::path app_data = local_app_data_path();
        const std::filesystem::path app_dir = module_directory();
        const std::filesystem::path install_root = app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2";
        const std::filesystem::path status_path = app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2.status";
        const std::filesystem::path log_path = app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2.install.log";
        const std::filesystem::path installer_path = app_dir / L"resources" / L"ai" / L"depth_anything_v2_install.ps1";
        const std::filesystem::path worker_path = app_dir / L"resources" / L"ai" / L"depth_anything_v2_worker.py";

        HANDLE process = nullptr;
        HANDLE job = nullptr;
        HANDLE log_file = INVALID_HANDLE_VALUE;
        HANDLE null_input = INVALID_HANDLE_VALUE;

        try
        {

            if (app_data.empty() || app_dir.empty())
            {

                throw std::runtime_error("Could not locate LocalAppData or the application directory.");
            }

            if (!std::filesystem::exists(installer_path) || !std::filesystem::exists(worker_path))
            {

                throw std::runtime_error("The Depth Anything V2 installer resources are missing beside Tri_Player.exe.");
            }

            std::filesystem::create_directories(install_root.parent_path());
            std::error_code remove_error;
            std::filesystem::remove(status_path, remove_error);

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_stop_requested)
                {

                    g_state.installing = false;
                    g_state.message = "Installation cancelled during shutdown.";
                    return;
                }
            }

            SECURITY_ATTRIBUTES inherited_handles{};
            inherited_handles.nLength = sizeof(inherited_handles);
            inherited_handles.bInheritHandle = TRUE;
            log_file = CreateFileW(log_path.c_str(), FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited_handles, OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                &inherited_handles, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (log_file == INVALID_HANDLE_VALUE || null_input == INVALID_HANDLE_VALUE)
            {

                throw std::runtime_error("Could not open the installer log or input handle.");
            }

            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = null_input;
            startup.hStdOutput = log_file;
            startup.hStdError = log_file;

            PROCESS_INFORMATION process_info{};
            std::wstring command = L"powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " +
                quote_argument(installer_path.wstring()) +
                L" -InstallRoot " + quote_argument(install_root.wstring()) +
                L" -StatusFile " + quote_argument(status_path.wstring()) +
                L" -WorkerScript " + quote_argument(worker_path.wstring());

            std::vector<wchar_t> command_buffer(command.begin(), command.end());
            command_buffer.push_back(L'\0');

            job = CreateJobObjectW(nullptr, nullptr);
            if (!job)
            {

                throw std::runtime_error("Could not create a Windows process job for the model installer.");
            }

            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                          &limits, sizeof(limits)))
            {

                CloseHandle(job);
                job = nullptr;
                throw std::runtime_error("Could not configure installer process cleanup.");
            }

            const BOOL created = CreateProcessW(nullptr, command_buffer.data(), nullptr, nullptr,
                TRUE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED, nullptr,
                app_dir.c_str(), &startup, &process_info);
            if (!created)
            {

                CloseHandle(job);
                job = nullptr;
                throw std::runtime_error("Could not start the isolated model installer. Windows error " +
                                         std::to_string(GetLastError()) + ".");
            }

            process = process_info.hProcess;
            if (!AssignProcessToJobObject(job, process))
            {

                const DWORD error = GetLastError();
                TerminateProcess(process, 1);
                WaitForSingleObject(process, INFINITE);
                CloseHandle(process_info.hThread);
                CloseHandle(process);
                process = nullptr;
                CloseHandle(job);
                job = nullptr;
                throw std::runtime_error("Could not contain the installer process tree. Windows error " +
                                         std::to_string(error) + ".");
            }

            if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1))
            {

                const DWORD error = GetLastError();
                TerminateJobObject(job, 1);
                WaitForSingleObject(process, INFINITE);
                CloseHandle(process_info.hThread);
                CloseHandle(process);
                process = nullptr;
                CloseHandle(job);
                job = nullptr;
                throw std::runtime_error("Could not resume the isolated model installer. Windows error " +
                                         std::to_string(error) + ".");
            }

            CloseHandle(process_info.hThread);
            {

                std::lock_guard<std::mutex> lock(g_mutex);
                g_process = process;
                g_job = job;
                if (g_stop_requested)
                {

                    TerminateJobObject(g_job, 1);
                }
            }

            app_log("depth-installer", "Started Depth Anything V2 installation process");

            while (WaitForSingleObject(process, 350) == WAIT_TIMEOUT)
            {

                read_status_file(status_path);

                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_stop_requested)
                {

                    if (g_job)
                    {

                        TerminateJobObject(g_job, 1);
                    }
                    else if (g_process)
                    {

                        TerminateProcess(g_process, 1);
                    }
                }
            }

            read_status_file(status_path);

            DWORD exit_code = 1;
            GetExitCodeProcess(process, &exit_code);

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                g_process = nullptr;
                g_job = nullptr;
                if (g_stop_requested)
                {

                    g_state.installing = false;
                    g_state.failed = false;
                    g_state.message = "Installation cancelled because Tri_Player is shutting down.";
                }
                else if (exit_code == 0 && manifest_is_valid(install_root))
                {

                    g_state.installed = true;
                    g_state.installing = false;
                    g_state.failed = false;
                    g_state.progress_percent = 100;
                    if (g_state.message.empty())
                    {

                        g_state.message = "Depth Anything V2 Small is installed and passed its inference test.";
                    }
                }
                else
                {

                    g_state.installed = false;
                    g_state.installing = false;
                    g_state.failed = true;
                    if (g_state.message.empty() || g_state.progress_percent >= 100)
                    {

                        g_state.message = "Installation did not produce a valid, inference-tested environment. See the installer log in LocalAppData.";
                    }
                }
                g_state_initialized = true;
            }

            if (exit_code == 0 && manifest_is_valid(install_root))
            {

                app_log("depth-installer", "Depth Anything V2 Small installation and inference smoke test completed");
            }
            else
            {

                const std::string tail = read_log_tail(log_path);
                app_log("depth-installer", "Depth Anything V2 installation failed with exit code %lu; log tail: %s",
                        static_cast<unsigned long>(exit_code), tail.c_str());
            }
        }
        catch (const std::exception& exception)
        {

            std::lock_guard<std::mutex> lock(g_mutex);
            g_state.installing = false;
            g_state.failed = true;
            g_state.message = exception.what();
            g_state_initialized = true;
            app_log("depth-installer", "Installer exception: %s", exception.what());
        }

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_process == process)
            {

                g_process = nullptr;
            }
            if (g_job == job)
            {

                g_job = nullptr;
            }
        }

        if (process)
        {

            CloseHandle(process);
        }
        if (job)
        {

            CloseHandle(job);
        }
        if (log_file != INVALID_HANDLE_VALUE)
        {

            CloseHandle(log_file);
        }
        if (null_input != INVALID_HANDLE_VALUE)
        {

            CloseHandle(null_input);
        }
    }

}

void depth_installer_start(void)
{

    if (g_worker.joinable())
    {

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_state.installing)
            {

                return;
            }
        }

        g_worker.join();
    }

    const std::filesystem::path app_data = local_app_data_path();
    const std::filesystem::path install_root = app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2";
    if (manifest_is_valid(install_root))
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.installed = true;
        g_state.installing = false;
        g_state.failed = false;
        g_state.progress_percent = 100;
        g_state.message = "Depth Anything V2 Small is ready.";
        g_state_initialized = true;
        return;
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop_requested = false;
        g_state.installed = false;
        g_state.installing = true;
        g_state.failed = false;
        g_state.progress_percent = 0;
        g_state.message = "Starting the isolated Depth Anything V2 installer...";
        g_state.device.clear();
        g_state_initialized = true;
    }

    try
    {

        g_worker = std::thread(installer_worker_main);
    }
    catch (const std::exception& exception)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.installing = false;
        g_state.failed = true;
        g_state.message = exception.what();
        app_log("depth-installer", "Could not start installer worker thread: %s", exception.what());
    }
}

DepthInstallerSnapshot depth_installer_get_snapshot(void)
{

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_state_initialized)
        {

            return g_state;
        }
    }

    const std::filesystem::path app_data = local_app_data_path();
    const std::filesystem::path install_root = app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2";
    DepthInstallerSnapshot state;
    if (manifest_is_valid(install_root))
    {

        state.installed = true;
        state.progress_percent = 100;
        state.message = "Depth Anything V2 Small is ready.";
    }
    else
    {

        state.message = "Not installed. Select Depth Anything V2 to download its isolated runtime.";
    }

    set_state(state);
    return state;
}

void depth_installer_shutdown(void) noexcept
{

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop_requested = true;
        if (g_job)
        {

            TerminateJobObject(g_job, 1);
        }
        else if (g_process)
        {

            TerminateProcess(g_process, 1);
        }
    }

    if (g_worker.joinable())
    {

        g_worker.join();
    }
}
