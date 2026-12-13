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
