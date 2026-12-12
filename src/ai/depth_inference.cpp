/*
 * ai/depth_inference.cpp - Isolated Depth Anything V2 model service and inference.
 *
 * A single Python worker owns the loaded model while Depth is enabled. The
 * worker runs outside Tri_Player, so disabling the feature terminates the process
 * and releases its CUDA allocations without leaving model memory resident.
 */
#include "ai/depth_inference.h"
#include "core/log.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <condition_variable>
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
    std::condition_variable g_condition;
    std::thread g_worker;
    DepthInferenceSnapshot g_state;
    bool g_enabled = false;
    bool g_stop_requested = false;
    bool g_request_pending = false;
    std::filesystem::path g_pending_input;
    unsigned int g_pending_source_width = 0;
    unsigned int g_pending_source_height = 0;
    HANDLE g_process = nullptr;
    HANDLE g_job = nullptr;
    HANDLE g_stdin_write = nullptr;
    HANDLE g_stdout_read = nullptr;

    constexpr const char* kModelSha256 = "3152477ce0d8d6978d76b995120de97cb5b928701fd0f817769f59e249a16b70";

    std::filesystem::path local_app_data_path()
    {

        const DWORD required = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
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

    std::string path_to_utf8(const std::filesystem::path& path)
    {

        const std::wstring value = path.wstring();
        if (value.empty())
        {

            return {};
        }

        const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            value.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (required <= 1)
        {

            throw std::runtime_error("Could not encode an image path as UTF-8.");
        }

        std::string result(static_cast<std::size_t>(required), '\0');
        const int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            value.c_str(), -1, result.data(), required, nullptr, nullptr);
        if (written != required)
        {

            throw std::runtime_error("Could not encode an image path as UTF-8.");
        }

        result.resize(static_cast<std::size_t>(required - 1));
        return result;
    }

    std::string json_escape(const std::string& value)
    {

        std::string escaped;
        escaped.reserve(value.size() + 16);
        for (unsigned char character : value)
        {

            if (character == '"' || character == '\\')
            {

                escaped.push_back('\\');
                escaped.push_back(static_cast<char>(character));
            }
            else if (character == '\b')
            {

                escaped += "\\b";
            }
            else if (character == '\f')
            {

                escaped += "\\f";
            }
            else if (character == '\n')
            {

                escaped += "\\n";
            }
            else if (character == '\r')
            {

                escaped += "\\r";
            }
            else if (character == '\t')
            {

                escaped += "\\t";
            }
            else if (character < 0x20)
            {

                static constexpr char hex[] = "0123456789abcdef";
                escaped += "\\u00";
                escaped.push_back(hex[(character >> 4) & 0x0f]);
                escaped.push_back(hex[character & 0x0f]);
            }
            else
            {

                escaped.push_back(static_cast<char>(character));
            }
        }

        return escaped;
    }

    std::string json_request(const std::filesystem::path& input_path,
                             const std::filesystem::path& output_path)
    {

        return "{\"command\":\"infer\",\"input\":\"" +
            json_escape(path_to_utf8(input_path)) + "\",\"output\":\"" +
            json_escape(path_to_utf8(output_path)) + "\"}\n";
    }

    bool validate_depth_png(const std::filesystem::path& path,
                            unsigned int& width,
                            unsigned int& height)
    {

        std::ifstream file(path, std::ios::binary);
        if (!file)
        {

            return false;
        }

        std::array<unsigned char, 26> header{};
        file.read(reinterpret_cast<char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        if (file.gcount() != static_cast<std::streamsize>(header.size()))
        {

            return false;
        }

        const unsigned char signature[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        if (!std::equal(std::begin(signature), std::end(signature), header.begin()) ||
            header[12] != 'I' || header[13] != 'H' || header[14] != 'D' || header[15] != 'R')
        {

            return false;
        }

        width = (static_cast<unsigned int>(header[16]) << 24) |
                (static_cast<unsigned int>(header[17]) << 16) |
                (static_cast<unsigned int>(header[18]) << 8) |
                static_cast<unsigned int>(header[19]);
        height = (static_cast<unsigned int>(header[20]) << 24) |
                 (static_cast<unsigned int>(header[21]) << 16) |
                 (static_cast<unsigned int>(header[22]) << 8) |
                 static_cast<unsigned int>(header[23]);

        return width > 0 && height > 0 && header[24] == 16 && header[25] == 0;
    }

    bool cached_depth_map_is_valid(const std::filesystem::path& input_path,
                                   const std::filesystem::path& output_path,
                                   unsigned int expected_width,
                                   unsigned int expected_height,
                                   unsigned int* output_width = nullptr,
                                   unsigned int* output_height = nullptr)
    {

        unsigned int width = 0;
        unsigned int height = 0;
        if (!validate_depth_png(output_path, width, height) ||
            (expected_width > 0 && width != expected_width) ||
            (expected_height > 0 && height != expected_height))
        {

            return false;
        }

        std::error_code time_error;
        const auto input_time = std::filesystem::last_write_time(input_path, time_error);
        if (time_error)
        {

            return false;
        }
        const auto output_time = std::filesystem::last_write_time(output_path, time_error);
        if (time_error || output_time < input_time)
        {

            return false;
        }

        if (output_width)
        {

            *output_width = width;
        }
        if (output_height)
        {

            *output_height = height;
        }
        return true;
    }

    bool install_is_ready(const std::filesystem::path& install_root,
                          const std::filesystem::path& worker_path)
    {

        const std::filesystem::path python_path =
            install_root / L".venv" / L"Scripts" / L"python.exe";
        const std::filesystem::path model_path =
            install_root / L"model" / L"model.safetensors";
        const std::filesystem::path lock_path = install_root / L"requirements.lock";
        const std::filesystem::path manifest_path = install_root / L"install_manifest.json";

        if (!std::filesystem::is_regular_file(python_path) ||
            !std::filesystem::is_regular_file(worker_path) ||
            !std::filesystem::is_regular_file(model_path) ||
            !std::filesystem::is_regular_file(lock_path) ||
            !std::filesystem::is_regular_file(manifest_path))
        {

            return false;
        }

        std::ifstream manifest(manifest_path, std::ios::binary);
        if (!manifest)
        {

            return false;
        }

        const std::string content((std::istreambuf_iterator<char>(manifest)),
                                  std::istreambuf_iterator<char>());
        return content.find(kModelSha256) != std::string::npos &&
               content.find("depth-anything/Depth-Anything-V2-Small-hf") != std::string::npos &&
               content.find("inference_test_passed\": true") != std::string::npos &&
               content.find("dependency_lock_sha256") != std::string::npos &&
               content.find("uv_version") != std::string::npos;
    }

    bool read_pipe_line(HANDLE pipe, std::string& line)
    {

        line.clear();
        for (;;)
        {

            char character = 0;
            DWORD bytes_read = 0;
            if (!ReadFile(pipe, &character, 1, &bytes_read, nullptr) || bytes_read == 0)
            {

                return false;
            }

            if (character == '\n')
            {

                return true;
            }
            if (character != '\r' && line.size() < 8192)
            {

                line.push_back(character);
            }
        }
    }

    bool write_pipe_line(HANDLE pipe, const std::string& line)
    {

        std::size_t offset = 0;
        while (offset < line.size())
        {

            DWORD bytes_written = 0;
            const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(
                line.size() - offset, static_cast<std::size_t>(0x7fffffff)));
            if (!WriteFile(pipe, line.data() + offset, requested, &bytes_written, nullptr) ||
                bytes_written == 0)
            {

                return false;
            }
            offset += bytes_written;
        }

        return true;
    }

    void set_failure(const std::string& message)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_enabled = false;
        g_state.enabled = false;
        g_state.model_loading = false;
        g_state.model_ready = false;
        g_state.running = false;
        g_state.completed = false;
        g_state.failed = true;
        g_state.message = message;
    }

    void update_worker_stage(const std::string& line)
    {

        constexpr const char* prefix = "DEPTH_STAGE=";
        if (line.rfind(prefix, 0) != 0)
        {

            return;
        }

        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_enabled)
        {

            g_state.message = line.substr(std::char_traits<char>::length(prefix));
        }
    }

    void inference_service_main(void)
    {

        HANDLE process = nullptr;
        HANDLE job = nullptr;
        HANDLE stdin_write = nullptr;
        HANDLE stdout_read = nullptr;
        HANDLE child_stdin_read = nullptr;
        HANDLE child_stdout_write = nullptr;
        HANDLE log_file = INVALID_HANDLE_VALUE;

        try
        {

            const std::filesystem::path app_data = local_app_data_path();
            const std::filesystem::path app_dir = module_directory();
            const std::filesystem::path install_root =
                app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2";
            const std::filesystem::path log_path =
                app_data / L"Tri_Player" / L"AI" / L"DepthAnythingV2.inference.log";
            const std::filesystem::path python_path =
                install_root / L".venv" / L"Scripts" / L"python.exe";
            const std::filesystem::path worker_path =
                app_dir / L"resources" / L"ai" / L"depth_anything_v2_worker.py";
            const std::filesystem::path model_path = install_root / L"model";

            if (app_data.empty() || app_dir.empty())
            {

                throw std::runtime_error("Could not locate LocalAppData or the application directory.");
            }
            if (!install_is_ready(install_root, worker_path))
            {

                throw std::runtime_error("Depth Anything V2 Small is not installed and inference-tested. Use the Depth menu first.");
            }

            std::filesystem::create_directories(log_path.parent_path());
            SECURITY_ATTRIBUTES inherited_handles{};
            inherited_handles.nLength = sizeof(inherited_handles);
            inherited_handles.bInheritHandle = TRUE;

            if (!CreatePipe(&child_stdin_read, &stdin_write, &inherited_handles, 0) ||
                !SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0) ||
                !CreatePipe(&stdout_read, &child_stdout_write, &inherited_handles, 0) ||
                !SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0))
            {

                throw std::runtime_error("Could not create the Depth Anything V2 worker control pipes.");
            }

            log_file = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                &inherited_handles, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (log_file == INVALID_HANDLE_VALUE)
            {

                throw std::runtime_error("Could not open the Depth Anything V2 inference log.");
            }

            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = child_stdin_read;
            startup.hStdOutput = child_stdout_write;
            startup.hStdError = log_file;

            std::wstring command = L"\"" + python_path.wstring() +
                L"\" -X utf8 -u \"" + worker_path.wstring() +
                L"\" --model-dir \"" + model_path.wstring() + L"\" --serve";
            std::vector<wchar_t> command_buffer(command.begin(), command.end());
            command_buffer.push_back(L'\0');

            job = CreateJobObjectW(nullptr, nullptr);
            if (!job)
            {

                throw std::runtime_error("Could not create a Windows process job for the Depth Anything V2 service.");
            }

            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                          &limits, sizeof(limits)))
            {

                throw std::runtime_error("Could not configure Depth Anything V2 process cleanup.");
            }

            PROCESS_INFORMATION process_info{};
            const BOOL created = CreateProcessW(nullptr, command_buffer.data(), nullptr, nullptr,
                TRUE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED,
                nullptr, app_dir.c_str(), &startup, &process_info);
            if (!created)
            {

                throw std::runtime_error("Could not start the Depth Anything V2 model service. Windows error " +
                                         std::to_string(GetLastError()) + ".");
            }

            process = process_info.hProcess;
            if (!AssignProcessToJobObject(job, process))
            {

                const DWORD error = GetLastError();
                TerminateProcess(process, 1);
                WaitForSingleObject(process, INFINITE);
                CloseHandle(process_info.hThread);
                throw std::runtime_error("Could not contain the Depth Anything V2 service. Windows error " +
                                         std::to_string(error) + ".");
            }

            if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1))
            {

                const DWORD error = GetLastError();
                TerminateJobObject(job, 1);
                WaitForSingleObject(process, INFINITE);
                CloseHandle(process_info.hThread);
                throw std::runtime_error("Could not resume the Depth Anything V2 service. Windows error " +
                                         std::to_string(error) + ".");
            }
            CloseHandle(process_info.hThread);
            CloseHandle(child_stdin_read);
            child_stdin_read = nullptr;
            CloseHandle(child_stdout_write);
            child_stdout_write = nullptr;

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                g_process = process;
                g_job = job;
                g_stdin_write = stdin_write;
                g_stdout_read = stdout_read;
                g_state.log_path = log_path;
                if (g_stop_requested || !g_enabled)
                {

                    TerminateJobObject(job, 1);
                }
            }

            app_log("depth-inference", "Started persistent Depth Anything V2 Small model service");

            bool model_ready = false;
            std::string line;
            while (read_pipe_line(stdout_read, line))
            {

                update_worker_stage(line);
                if (line.rfind("DEPTH_READY\t", 0) == 0)
                {

                    const std::string device = line.substr(12);
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (g_enabled && !g_stop_requested)
                    {

                        g_state.model_loading = false;
                        g_state.model_ready = true;
                        g_state.message = "Depth Anything V2 Small loaded (" + device + ").";
                        model_ready = true;
                        app_log("depth-inference", "Depth Anything V2 Small model loaded on %s", device.c_str());
                    }
                    break;
                }
                if (line.rfind("DEPTH_ERROR\t", 0) == 0)
                {

                    throw std::runtime_error(line.substr(12));
                }
                if (!line.empty() && line.rfind("DEPTH_STAGE=", 0) != 0)
                {

                    app_log("depth-inference", "Model service output: %s", line.c_str());
                }
            }

            if (!model_ready)
            {

                std::lock_guard<std::mutex> lock(g_mutex);
                if (!g_stop_requested && g_enabled)
                {

                    throw std::runtime_error("The Depth Anything V2 service exited before the model was ready. Check the inference log.");
                }
            }

            while (model_ready)
            {

                std::filesystem::path input_path;
                std::filesystem::path output_path;
                unsigned int source_width = 0;
                unsigned int source_height = 0;
                {

                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_condition.wait(lock, []
                    {

                        return g_stop_requested || !g_enabled || g_request_pending;
                    });
                    if (g_stop_requested || !g_enabled)
                    {

                        break;
                    }

                    input_path = g_pending_input;
                    output_path = input_path.parent_path() /
                        (input_path.stem().wstring() + L"_depth.png");
                    source_width = g_pending_source_width;
                    source_height = g_pending_source_height;
                    g_pending_input.clear();
                    g_pending_source_width = 0;
                    g_pending_source_height = 0;
                    g_request_pending = false;
                    g_state.input_path = input_path;
                    g_state.output_path = output_path;
                    g_state.running = true;
                    g_state.completed = false;
                    g_state.failed = false;
                    g_state.exit_code = -1;
                    g_state.message = "Running depth inference on the current image...";
                }

                std::error_code file_error;
                if (!std::filesystem::is_regular_file(input_path, file_error) || file_error ||
                    std::filesystem::file_size(input_path, file_error) == 0 || file_error)
                {

                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_state.running = false;
                    g_state.failed = true;
                    g_state.message = "The selected source image is missing or empty.";
                    continue;
                }
                if (input_path == output_path)
                {

                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_state.running = false;
                    g_state.failed = true;
                    g_state.message = "The depth output path must not overwrite the original image.";
                    continue;
                }

                unsigned int cached_width = 0;
                unsigned int cached_height = 0;
                if (cached_depth_map_is_valid(input_path, output_path, source_width,
                                              source_height, &cached_width, &cached_height))
                {

                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_state.running = false;
                    g_state.completed = true;
                    g_state.failed = false;
                    g_state.exit_code = 0;
                    g_state.message = "Using saved depth map: " +
                        std::to_string(cached_width) + "x" + std::to_string(cached_height);
                    app_log("depth-inference", "Reusing saved depth map '%ls' for local image '%ls'",
                            output_path.c_str(), input_path.c_str());
                    continue;
                }

                const std::string request = json_request(input_path, output_path);
                if (!write_pipe_line(stdin_write, request))
                {

                    throw std::runtime_error("Could not send an image to the Depth Anything V2 service.");
                }

                bool request_finished = false;
                while (read_pipe_line(stdout_read, line))
                {

                    update_worker_stage(line);
                    if (line.rfind("DEPTH_RESULT\t", 0) == 0)
                    {

                        unsigned int output_width = 0;
                        unsigned int output_height = 0;
                        const bool valid_output = validate_depth_png(output_path,
                            output_width, output_height);
                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_state.running = false;
                        if (valid_output)
                        {

                            g_state.completed = true;
                            g_state.failed = false;
                            g_state.exit_code = 0;
                            g_state.message = "Depth map ready: " +
                                std::to_string(output_width) + "x" + std::to_string(output_height) +
                                ", 16-bit grayscale PNG";
                            app_log("depth-inference", "Depth map generated: '%ls' (%ux%u, 16-bit grayscale PNG)",
                                    output_path.c_str(), output_width, output_height);
                        }
                        else
                        {

                            g_state.completed = false;
                            g_state.failed = true;
                            g_state.exit_code = 1;
                            g_state.message = "Depth inference did not produce a valid 16-bit PNG. Check the inference log.";
                        }
                        request_finished = true;
                        break;
                    }
                    if (line.rfind("DEPTH_FAILED\t", 0) == 0)
                    {

                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_state.running = false;
                        g_state.completed = false;
                        g_state.failed = true;
                        g_state.exit_code = 1;
                        g_state.message = line.substr(13);
                        app_log("depth-inference", "Depth inference request failed: %s", g_state.message.c_str());
                        request_finished = true;
                        break;
                    }
                    if (line.rfind("DEPTH_ERROR\t", 0) == 0)
                    {

                        throw std::runtime_error(line.substr(12));
                    }
                    if (!line.empty() && line.rfind("DEPTH_STAGE=", 0) != 0)
                    {

                        app_log("depth-inference", "Inference service output: %s", line.c_str());
                    }
                }

                if (!request_finished)
                {

                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (!g_stop_requested && g_enabled)
                    {

                        throw std::runtime_error("The Depth Anything V2 service stopped during inference.");
                    }
                    break;
                }
            }
        }
        catch (const std::exception& exception)
        {

            bool stopping = false;
            {

                std::lock_guard<std::mutex> lock(g_mutex);
                stopping = g_stop_requested || !g_enabled;
            }
            if (!stopping)
            {

                set_failure(exception.what());
                app_log("depth-inference", "Model service error: %s", exception.what());
            }
        }

        if (job)
        {

            if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
            {

                TerminateJobObject(job, 0);
                WaitForSingleObject(process, INFINITE);
            }
        }
        else if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
        {

            TerminateProcess(process, 0);
            WaitForSingleObject(process, INFINITE);
        }

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_process == process) g_process = nullptr;
            if (g_job == job) g_job = nullptr;
            if (g_stdin_write == stdin_write) g_stdin_write = nullptr;
            if (g_stdout_read == stdout_read) g_stdout_read = nullptr;
            if (g_state.model_ready || g_state.model_loading)
            {

                g_state.model_ready = false;
                g_state.model_loading = false;
                if (!g_enabled)
                {

                    g_state.enabled = false;
                    g_state.running = false;
                }
            }
            if (!g_enabled && !g_state.failed)
            {

                g_state.message = "Depth Anything V2 is off; the worker and model have been unloaded.";
            }
        }

        if (process) CloseHandle(process);
        if (job) CloseHandle(job);
        if (stdin_write) CloseHandle(stdin_write);
        if (stdout_read) CloseHandle(stdout_read);
        if (child_stdin_read) CloseHandle(child_stdin_read);
        if (child_stdout_write) CloseHandle(child_stdout_write);
        if (log_file != INVALID_HANDLE_VALUE) CloseHandle(log_file);
    }

}

bool depth_inference_set_enabled(bool enabled)
{

    if (enabled)
    {

        if (g_worker.joinable())
        {

            {

                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_enabled)
                {

                    return true;
                }
            }
            g_worker.join();
        }

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_enabled)
            {

                return true;
            }
            g_enabled = true;
            g_stop_requested = false;
            g_request_pending = false;
            g_pending_input.clear();
            g_pending_source_width = 0;
            g_pending_source_height = 0;
            g_state = {};
            g_state.enabled = true;
            g_state.model_loading = true;
            g_state.message = "Loading Depth Anything V2 Small into GPU memory...";
        }

        try
        {

            g_worker = std::thread(inference_service_main);
        }
        catch (const std::exception& exception)
        {

            set_failure(exception.what());
            app_log("depth-inference", "Could not start model service thread: %s", exception.what());
            return false;
        }

        app_log("depth-inference", "Depth feature enabled; starting persistent model service");
        return true;
    }

    HANDLE job = nullptr;
    HANDLE process = nullptr;
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_enabled && !g_worker.joinable())
        {

            return true;
        }
        g_enabled = false;
        g_stop_requested = true;
        g_request_pending = false;
        g_pending_input.clear();
        g_pending_source_width = 0;
        g_pending_source_height = 0;
        g_state.enabled = false;
        g_state.model_loading = false;
        g_state.model_ready = false;
        g_state.running = false;
        g_state.completed = false;
        g_state.message = "Stopping Depth Anything V2 and releasing GPU memory...";
        job = g_job;
        process = g_process;
        if (job)
        {

            if (!TerminateJobObject(job, 0) && process)
            {

                TerminateProcess(process, 0);
            }
        }
        else if (process)
        {

            TerminateProcess(process, 0);
        }
    }
    g_condition.notify_all();

    if (g_worker.joinable())
    {

        g_worker.join();
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.enabled = false;
        g_state.model_loading = false;
        g_state.model_ready = false;
        g_state.running = false;
        if (!g_state.failed)
        {

            g_state.message = "Depth Anything V2 is off; the worker and model have been unloaded.";
        }
    }

    app_log("depth-inference", "Depth feature disabled; model worker terminated and GPU allocations released");
    return true;
}

bool depth_inference_is_enabled(void)
{

    std::lock_guard<std::mutex> lock(g_mutex);
    return g_enabled;
}

bool depth_inference_request(const std::filesystem::path& input_path,
                             unsigned int source_width,
                             unsigned int source_height)
{

    if (input_path.empty())
    {

        return false;
    }

    std::error_code file_error;
    if (!std::filesystem::is_regular_file(input_path, file_error) || file_error ||
        std::filesystem::file_size(input_path, file_error) == 0 || file_error)
    {

        return false;
    }

    const std::filesystem::path output_path = input_path.parent_path() /
        (input_path.stem().wstring() + L"_depth.png");
    unsigned int cached_width = 0;
    unsigned int cached_height = 0;
    const bool cached_output_available = cached_depth_map_is_valid(
        input_path, output_path, source_width, source_height, &cached_width, &cached_height);

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_enabled || g_stop_requested)
        {

            return false;
        }
        if (g_state.running && g_state.input_path == input_path)
        {

            g_request_pending = false;
            g_pending_input.clear();
            g_pending_source_width = 0;
            g_pending_source_height = 0;
            return true;
        }
        if (g_request_pending && g_pending_input == input_path)
        {

            return true;
        }
        if (cached_output_available && !g_state.running && !g_request_pending)
        {

            g_state.input_path = input_path;
            g_state.output_path = output_path;
            g_state.running = false;
            g_state.completed = true;
            g_state.failed = false;
            g_state.exit_code = 0;
            g_state.message = "Using saved depth map: " +
                std::to_string(cached_width) + "x" + std::to_string(cached_height);
            app_log("depth-inference", "Reusing saved depth map '%ls' for local image '%ls'",
                    output_path.c_str(), input_path.c_str());
            return true;
        }
        g_pending_input = input_path;
        g_pending_source_width = source_width;
        g_pending_source_height = source_height;
        g_request_pending = true;
        if (!g_state.running)
        {

            g_state.input_path = input_path;
            g_state.output_path = output_path;
            g_state.running = true;
            g_state.completed = false;
            g_state.failed = false;
            g_state.message = g_state.model_ready
                ? "Preparing depth inference..."
                : "Image queued; waiting for Depth Anything V2 to load...";
        }
        else
        {

            g_state.message = "The current image is processing; the newly selected image is queued next.";
        }
    }
    g_condition.notify_one();
    app_log("depth-inference", "Queued image for depth inference: '%ls'", input_path.c_str());
    return true;
}

bool depth_inference_start(const std::filesystem::path& input_path)
{

    return depth_inference_request(input_path);
}

DepthInferenceSnapshot depth_inference_get_snapshot(void)
{

    std::lock_guard<std::mutex> lock(g_mutex);
    return g_state;
}

void depth_inference_shutdown(void) noexcept
{

    depth_inference_set_enabled(false);
}
