/*
 * app/app_paths.cpp - Executable-relative resources and per-user data paths.
 *
 * Resolves packaged resources beside the running executable while keeping
 * writable settings, bookmarks, logs, browser state, and other persistent data
 * in the user's Tri_Player data directory. Windows builds normally use
 * %LOCALAPPDATA%; non-Windows builds use XDG_DATA_HOME or ~/.local/share.
 *
 * LEGACY DATA MIGRATION
 * ---------------------
 * initialize() creates the user-data directory and copies recognized files
 * from earlier working-directory, executable-directory, and roaming-AppData
 * locations when the destination does not already exist. The original files
 * are preserved. Resource lookup remains executable-relative and is not
 * redirected into the writable data directory.
 *
 * C INTEROP
 * ---------
 * app_paths_user_data_file_w() exposes a UTF-16 path helper for C callers that
 * need a file below the user-data directory. It creates the base directory and
 * reports failure for invalid arguments, an undersized output buffer, or a
 * directory-creation failure.
 */
#include "app/app_paths.h"
#include "app/app_paths_c.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace
{

#ifdef _WIN32

    std::filesystem::path environment_path(const wchar_t* name)
    {

        const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
        if (required == 0)
        {

            return {};
        }

        std::wstring value(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(name, value.data(), required);
        if (length == 0 || length >= required)
        {

            return {};
        }

        value.resize(length);
        return std::filesystem::path(value);
    }

#endif

    bool copy_legacy_file(const std::filesystem::path& source,
                          const std::filesystem::path& destination)
    {

        if (source.empty() || destination.empty() || source == destination)
        {

            return false;
        }

        std::error_code error;
        if (std::filesystem::exists(destination, error) || error)
        {

            return false;
        }

        error.clear();
        if (!std::filesystem::is_regular_file(source, error) || error)
        {

            return false;
        }

        error.clear();
        std::filesystem::create_directories(destination.parent_path(), error);
        if (error)
        {

            return false;
        }

        error.clear();
        return std::filesystem::copy_file(source, destination,
                                          std::filesystem::copy_options::none, error) && !error;
    }

    void migrate_legacy_file(const std::filesystem::path& filename,
                             bool prefer_executable_directory)
    {

        const std::filesystem::path destination = app_paths::user_data_file(filename);
        std::error_code error;
        const std::filesystem::path current = std::filesystem::current_path(error);
        const std::filesystem::path executable = app_paths::executable_directory();

        if (prefer_executable_directory)
        {

            if (copy_legacy_file(executable / filename, destination))
            {

                return;
            }

            copy_legacy_file(current / filename, destination);
        }
        else
        {

            if (copy_legacy_file(current / filename, destination))
            {

                return;
            }

            copy_legacy_file(executable / filename, destination);
        }
    }

    void migrate_legacy_files(void)
    {

#ifdef _WIN32
        const std::filesystem::path roaming_data = environment_path(L"APPDATA");
        if (!roaming_data.empty())
        {

            copy_legacy_file(roaming_data / L"Tri_Player" / L"devices.ini",
                             app_paths::user_data_file(L"devices.ini"));
        }
#endif

        migrate_legacy_file("devices.ini", false);
        migrate_legacy_file("imgui.ini", false);
        migrate_legacy_file("tri_player.log", false);
        migrate_legacy_file("bookmarks.txt", true);
        migrate_legacy_file("browser_bookmarks.txt", true);
        migrate_legacy_file("keon2_calib.csv", false);
        migrate_legacy_file("keon2_calib_summary.csv", false);
    }

}

namespace app_paths
{

std::filesystem::path executable_directory(void)
{

#ifdef _WIN32
    wchar_t buffer[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer,
                                            static_cast<DWORD>(std::size(buffer)));
    if (length > 0 && length < std::size(buffer))
    {

        return std::filesystem::path(buffer).parent_path();
    }
#endif

    std::error_code error;
    return std::filesystem::current_path(error);
}

std::filesystem::path resource_path(const std::filesystem::path& relative_path)
{

    return executable_directory() / relative_path;
}

std::filesystem::path user_data_directory(void)
{

#ifdef _WIN32
    std::filesystem::path base = environment_path(L"LOCALAPPDATA");
    if (base.empty())
    {

        base = environment_path(L"USERPROFILE");
        if (!base.empty())
        {

            base /= L"AppData";
            base /= L"Local";
        }
    }
    if (base.empty())
    {

        base = executable_directory() / L"user-data";
    }
#else
    const char* base_value = std::getenv("XDG_DATA_HOME");
    std::filesystem::path base;
    if (base_value && *base_value)
    {

        base = base_value;
    }
    else
    {

        const char* home = std::getenv("HOME");
        base = home && *home
            ? std::filesystem::path(home) / ".local" / "share"
            : std::filesystem::current_path();
    }
#endif

    return base / "Tri_Player";
}

std::filesystem::path user_data_file(const std::filesystem::path& relative_path)
{

    return user_data_directory() / relative_path;
}

std::string path_to_utf8(const std::filesystem::path& path)
{

    const std::u8string value = path.u8string();
    return std::string(value.begin(), value.end());
}

bool initialize(void)
{

    std::error_code error;
    std::filesystem::create_directories(user_data_directory(), error);
    if (error)
    {

        return false;
    }

    migrate_legacy_files();
    return true;
}

}

extern "C" int app_paths_user_data_file_w(const wchar_t* filename,
                                             wchar_t* output,
                                             size_t output_count)
{

    if (!filename || !*filename || !output || output_count == 0)
    {

        return 0;
    }

    std::error_code error;
    const std::filesystem::path directory = app_paths::user_data_directory();
    std::filesystem::create_directories(directory, error);
    if (error)
    {

        return 0;
    }

    const std::wstring value = (directory / filename).wstring();
    if (value.size() + 1 > output_count)
    {

        return 0;
    }

    std::copy(value.begin(), value.end(), output);
    output[value.size()] = L'\0';
    return 1;
}
