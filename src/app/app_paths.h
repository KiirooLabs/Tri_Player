/*
 * app/app_paths.h - Executable-relative resource and per-user data path API.
 *
 * DESIGN / WHY RESOURCE AND DATA PATHS ARE SEPARATE
 * ------------------------------------------------
 * Packaged resources belong beside Tri_Player.exe and are treated as
 * read-only application files. Settings, bookmarks, logs, browser state, and
 * other writable state belong in a per-user Tri_Player directory so upgrades
 * can replace program files without replacing user data.
 *
 * PATH FUNCTIONS
 * --------------
 * executable_directory()
 *   Returns the directory containing the running executable. If the platform
 *   executable path cannot be obtained, it falls back to the current directory.
 *
 * resource_path(relative_path)
 *   Resolves a packaged resource relative to executable_directory(). It does
 *   not search the user-data directory.
 *
 * user_data_directory() / user_data_file(relative_path)
 *   Resolve the persistent user-data directory and a file beneath it. On
 *   Windows the base is LOCALAPPDATA; non-Windows builds use XDG_DATA_HOME or
 *   ~/.local/share, with a current-directory fallback when neither is set.
 *
 * path_to_utf8(path)
 *   Converts a filesystem path to UTF-8 for interfaces that exchange text paths.
 *
 * INITIALIZATION AND MIGRATION
 * ----------------------------
 * initialize() creates the user-data directory and copies recognized legacy
 * settings, bookmarks, logs, and calibration files when their new destination
 * does not already exist. Existing destination files are never overwritten,
 * and source files are left in place. Call this before subsystems access
 * persistent application data.
 */
#ifndef APP_APP_PATHS_H
#define APP_APP_PATHS_H

#include <filesystem>
#include <string>

namespace app_paths
{

std::filesystem::path executable_directory(void);
std::filesystem::path resource_path(const std::filesystem::path& relative_path);
std::filesystem::path user_data_directory(void);
std::filesystem::path user_data_file(const std::filesystem::path& relative_path);
std::string path_to_utf8(const std::filesystem::path& path);
bool initialize(void);

}

#endif
