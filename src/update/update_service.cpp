/*
 * update/update_service.cpp - GitHub release checking and verified installer handoff.
 *
 * Queries the public Tri_Player GitHub Releases API with WinHTTP, parses release
 * metadata, compares semantic versions against the embedded application version,
 * and publishes a thread-safe Snapshot for the Help/update UI. Network checks and
 * installer downloads run on a worker thread rather than blocking the render loop.
 *
 * RELEASE SELECTION AND CACHE
 * ---------------------------
 * Draft releases and malformed tags are ignored. Stable builds exclude prereleases;
 * beta and development builds may select stable or prerelease versions. Successful
 * results are cached in the per-user application-data directory and reused for the
 * configured cache interval unless the caller explicitly forces another check.
 *
 * VERIFIED INSTALLER FLOW
 * -----------------------
 * In-app installation is limited to an executable whose directory matches the
 * install location registered by the installer. A compatible release must expose
 * the expected version-specific setup asset and a GitHub SHA-256 digest. The
 * download path validates the release URL and size, writes to a temporary file,
 * verifies the digest and x64 PE architecture, and only then marks the installer
 * ready. User confirmation launches the verified setup with /TRIPLAYERUPDATE and
 * signals the application to perform its orderly shutdown.
 *
 * Keep HTTP work, hashing, cancellation, worker lifetime, and UI-visible state
 * coordinated through the service mutex and Snapshot API; the renderer should only
 * read copied state and request operations through the public functions.
 */
#include "update/update_service.h"

#include "app/app_paths.h"
#include "app/app_version.h"
#include "core/log.h"

#include <nlohmann/json.hpp>

#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <exception>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace update_service
{
namespace
{

using Json = nlohmann::json;

constexpr wchar_t kGitHubHost[] = L"api.github.com";
constexpr wchar_t kGitHubPath[] = L"/repos/KiirooLabs/Tri_Player/releases?per_page=30";
constexpr char kInstallerAssetName[] = "Tri_Player_Setup_x64.exe";
constexpr std::uint64_t kMaximumInstallerBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaximumResponseBytes = 8U * 1024U * 1024U;
constexpr std::size_t kMaximumReleaseNotesBytes = 16000U;
constexpr std::int64_t kCacheLifetimeSeconds = 86400;

std::mutex g_mutex;
std::thread g_worker;
Snapshot g_snapshot;
std::int64_t g_last_successful_check = 0;
bool g_initialized = false;
bool g_shutdown_requested = false;
std::atomic_bool g_download_cancel_requested{false};
bool g_install_handoff_requested = false;
std::filesystem::path g_downloaded_installer_path;

struct SemanticVersion
{
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    std::uint64_t patch = 0;
    std::vector<std::string> prerelease;
};

struct HttpResponse
{
    DWORD status_code = 0;
    std::string body;
    std::string error;
};

class WinHttpHandle
{
public:
    explicit WinHttpHandle(HINTERNET handle = nullptr) : handle_(handle) {}
    ~WinHttpHandle()
    {
        if (handle_)
        {
            WinHttpCloseHandle(handle_);
        }
    }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    HINTERNET get(void) const
    {
        return handle_;
    }

private:
    HINTERNET handle_;
};

bool parse_unsigned(std::string_view value, std::uint64_t& output)
{
    if (value.empty() || (value.size() > 1 && value.front() == '0'))
    {
        return false;
    }

    const auto result = std::from_chars(value.data(), value.data() + value.size(), output);
    return result.ec == std::errc() && result.ptr == value.data() + value.size();
}

bool valid_identifier(std::string_view value)
{
    if (value.empty())
    {
        return false;
    }

    for (const unsigned char character : value)
    {
        const bool digit = character >= '0' && character <= '9';
        const bool upper = character >= 'A' && character <= 'Z';
        const bool lower = character >= 'a' && character <= 'z';
        if (!digit && !upper && !lower && character != '-')
        {
            return false;
        }
    }

    return true;
}

bool parse_semantic_version(std::string value, SemanticVersion& version)
{
    if (!value.empty() && value.front() == 'v')
    {
        value.erase(value.begin());
    }

    const std::size_t build_position = value.find('+');
    if (build_position != std::string::npos)
    {
        const std::string build_metadata = value.substr(build_position + 1);
        if (build_metadata.empty())
        {
            return false;
        }
        std::size_t metadata_start = 0;
        while (metadata_start <= build_metadata.size())
        {
            const std::size_t metadata_end = build_metadata.find('.', metadata_start);
            const std::string_view identifier(build_metadata.data() + metadata_start,
                (metadata_end == std::string::npos ? build_metadata.size() : metadata_end) - metadata_start);
            if (!valid_identifier(identifier))
            {
                return false;
            }
            if (metadata_end == std::string::npos)
            {
                break;
            }
            metadata_start = metadata_end + 1;
        }
        value.resize(build_position);
    }

    std::string prerelease;
    const std::size_t prerelease_position = value.find('-');
    if (prerelease_position != std::string::npos)
    {
        prerelease = value.substr(prerelease_position + 1);
        value.resize(prerelease_position);
        if (prerelease.empty())
        {
            return false;
        }
    }

    const std::size_t first_dot = value.find('.');
    const std::size_t second_dot = first_dot == std::string::npos
        ? std::string::npos
        : value.find('.', first_dot + 1);
    if (first_dot == std::string::npos || second_dot == std::string::npos ||
        value.find('.', second_dot + 1) != std::string::npos)
    {
        return false;
    }

    if (!parse_unsigned(std::string_view(value).substr(0, first_dot), version.major) ||
        !parse_unsigned(std::string_view(value).substr(first_dot + 1,
            second_dot - first_dot - 1), version.minor) ||
        !parse_unsigned(std::string_view(value).substr(second_dot + 1), version.patch))
    {
        return false;
    }

    version.prerelease.clear();
    if (!prerelease.empty())
    {
        std::size_t start = 0;
        while (start <= prerelease.size())
        {
            const std::size_t end = prerelease.find('.', start);
            const std::string_view identifier(prerelease.data() + start,
                (end == std::string::npos ? prerelease.size() : end) - start);
            if (!valid_identifier(identifier))
            {
                return false;
            }

            const bool numeric = std::all_of(identifier.begin(), identifier.end(),
                [](unsigned char character) { return character >= '0' && character <= '9'; });
            if (numeric && identifier.size() > 1 && identifier.front() == '0')
            {
                return false;
            }

            version.prerelease.emplace_back(identifier);
            if (end == std::string::npos)
            {
                break;
            }
            start = end + 1;
        }
    }

    return true;
}

bool is_numeric_identifier(const std::string& value)
{
    return !value.empty() && std::all_of(value.begin(), value.end(),
        [](unsigned char character) { return character >= '0' && character <= '9'; });
}

int compare_prerelease(const std::vector<std::string>& left,
                       const std::vector<std::string>& right)
{
    if (left.empty() && right.empty()) return 0;
    if (left.empty()) return 1;
    if (right.empty()) return -1;

    const std::size_t count = std::min(left.size(), right.size());
    for (std::size_t index = 0; index < count; ++index)
    {
        const bool left_numeric = is_numeric_identifier(left[index]);
        const bool right_numeric = is_numeric_identifier(right[index]);
        if (left_numeric && right_numeric)
        {
            if (left[index].size() != right[index].size())
            {
                return left[index].size() < right[index].size() ? -1 : 1;
            }
            if (left[index] != right[index])
            {
                return left[index] < right[index] ? -1 : 1;
            }
        }
        else if (left_numeric != right_numeric)
        {
            return left_numeric ? -1 : 1;
        }
        else if (left[index] != right[index])
        {
            return left[index] < right[index] ? -1 : 1;
        }
    }

    if (left.size() == right.size()) return 0;
    return left.size() < right.size() ? -1 : 1;
}

int compare_versions(const SemanticVersion& left, const SemanticVersion& right)
{
    if (left.major != right.major) return left.major < right.major ? -1 : 1;
    if (left.minor != right.minor) return left.minor < right.minor ? -1 : 1;
    if (left.patch != right.patch) return left.patch < right.patch ? -1 : 1;
    return compare_prerelease(left.prerelease, right.prerelease);
}

std::string json_string(const Json& object, const char* key)
{
    const auto iterator = object.find(key);
    if (iterator == object.end() || !iterator->is_string())
    {
        return {};
    }
    return iterator->get<std::string>();
}

bool json_boolean(const Json& object, const char* key, bool default_value)
{
    const auto iterator = object.find(key);
    if (iterator == object.end() || !iterator->is_boolean())
    {
        return default_value;
    }
    return iterator->get<bool>();
}

std::string safe_release_url(const std::string& value)
{
    constexpr std::string_view prefix = "https://github.com/KiirooLabs/Tri_Player/releases/tag/";
    if (value.rfind(prefix.data(), 0) != 0)
    {
        return {};
    }
    return value;
}

std::string truncate_release_notes(std::string value)
{
    if (value.size() <= kMaximumReleaseNotesBytes)
    {
        return value;
    }

    value.resize(kMaximumReleaseNotesBytes);
    std::size_t sequence_start = value.size() - 1;
    while (sequence_start > 0 &&
           (static_cast<unsigned char>(value[sequence_start]) & 0xC0U) == 0x80U)
    {
        --sequence_start;
    }
    const unsigned char lead = static_cast<unsigned char>(value[sequence_start]);
    const std::size_t sequence_length = lead < 0x80U ? 1U :
        (lead & 0xE0U) == 0xC0U ? 2U :
        (lead & 0xF0U) == 0xE0U ? 3U :
        (lead & 0xF8U) == 0xF0U ? 4U : 1U;
    if (sequence_start + sequence_length > value.size())
    {
        value.resize(sequence_start);
    }
    value += "\n\n[Release notes truncated]";
    return value;
}

std::string format_utc_time(std::int64_t timestamp)
{
    if (timestamp <= 0)
    {
        return {};
    }

    const std::time_t raw_time = static_cast<std::time_t>(timestamp);
    std::tm utc_time{};
    if (gmtime_s(&utc_time, &raw_time) != 0)
    {
        return {};
    }

    char buffer[40]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M UTC", &utc_time) == 0)
    {
        return {};
    }
    return buffer;
}

std::int64_t current_unix_time(void)
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::wstring widen_ascii(const std::string& value)
{
    return std::wstring(value.begin(), value.end());
}

HttpResponse request_github_releases(void)
{
    HttpResponse response;
    std::wstring user_agent = L"Tri_Player/";
    user_agent += widen_ascii(TRI_PLAYER_VERSION_STRING);
    WinHttpHandle session(WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.get())
    {
        response.error = "Could not initialize the Windows HTTPS client (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return response;
    }

    WinHttpSetTimeouts(session.get(), 3000, 5000, 5000, 5000);

    WinHttpHandle connection(WinHttpConnect(session.get(), kGitHubHost,
                                             INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection.get())
    {
        response.error = "Could not connect to api.github.com (WinHTTP error " +
            std::to_string(GetLastError()) + "). Check your network, DNS, or proxy settings.";
        return response;
    }

    WinHttpHandle request(WinHttpOpenRequest(connection.get(), L"GET", kGitHubPath,
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request.get())
    {
        response.error = "Could not create the GitHub HTTPS request (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return response;
    }

    const wchar_t headers[] =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2026-03-10\r\n";
    if (!WinHttpAddRequestHeaders(request.get(), headers,
            static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
    {
        response.error = "Could not prepare the GitHub API request headers (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return response;
    }

    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr))
    {
        response.error = "The GitHub HTTPS request failed (WinHTTP error " +
            std::to_string(GetLastError()) + "). Check your internet connection, DNS, firewall, or proxy.";
        return response;
    }

    DWORD status_size = sizeof(response.status_code);
    if (!WinHttpQueryHeaders(request.get(),
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &response.status_code,
            &status_size, WINHTTP_NO_HEADER_INDEX))
    {
        response.error = "GitHub responded, but its HTTP status could not be read (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return response;
    }

    if (response.status_code != 200)
    {
        if (response.status_code == 403 || response.status_code == 429)
        {
            response.error = "GitHub rate-limited the update check (HTTP " +
                std::to_string(response.status_code) + "). Wait a while and try again.";
        }
        else
        {
            response.error = "GitHub returned HTTP " + std::to_string(response.status_code) +
                " while checking releases.";
        }
        return response;
    }

    for (;;)
    {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.get(), &available))
        {
            response.error = "Could not read the GitHub response (WinHTTP error " +
                std::to_string(GetLastError()) + ").";
            response.body.clear();
            return response;
        }

        if (available == 0)
        {
            break;
        }

        if (static_cast<std::size_t>(available) > kMaximumResponseBytes - response.body.size())
        {
            response.error = "GitHub's release response exceeded the 8 MiB safety limit.";
            response.body.clear();
            return response;
        }

        const std::size_t old_size = response.body.size();
        response.body.resize(old_size + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), response.body.data() + old_size,
                             available, &read))
        {
            response.error = "Could not finish reading the GitHub response (WinHTTP error " +
                std::to_string(GetLastError()) + ").";
            response.body.clear();
            return response;
        }
        response.body.resize(old_size + read);
        if (read == 0)
        {
            break;
        }
    }

    return response;
}

bool is_sha256_digest(const std::string& value, std::string& digest)
{
    if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    {
        return false;
    }

    digest = value.substr(7);
    for (char& character : digest)
    {
        if (!((character >= '0' && character <= '9') ||
              (character >= 'a' && character <= 'f') ||
              (character >= 'A' && character <= 'F')))
        {
            return false;
        }
        if (character >= 'A' && character <= 'F')
        {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return true;
}

void read_installer_asset(const Json& release, const std::string& tag, Snapshot& result)
{
    const auto assets = release.find("assets");
    if (assets == release.end() || !assets->is_array())
    {
        return;
    }

    const std::string expected_url =
        "https://github.com/KiirooLabs/Tri_Player/releases/download/" + tag + "/" + kInstallerAssetName;

    for (const Json& asset : *assets)
    {
        if (!asset.is_object() || json_string(asset, "name") != kInstallerAssetName)
        {
            continue;
        }

        const std::string state = json_string(asset, "state");
        const std::string url = json_string(asset, "browser_download_url");
        const auto size = asset.find("size");
        std::uint64_t asset_size = 0;
        if (size != asset.end() && size->is_number_unsigned())
        {
            asset_size = size->get<std::uint64_t>();
        }
        else if (size != asset.end() && size->is_number_integer())
        {
            const std::int64_t signed_size = size->get<std::int64_t>();
            if (signed_size > 0)
            {
                asset_size = static_cast<std::uint64_t>(signed_size);
            }
        }

        if (state != "uploaded" || url != expected_url || asset_size == 0 ||
            asset_size > kMaximumInstallerBytes)
        {
            return;
        }

        result.installer_available = true;
        result.installer_download_url = url;
        result.installer_size = asset_size;

        std::string digest;
        if (is_sha256_digest(json_string(asset, "digest"), digest))
        {
            result.installer_download_supported = true;
            result.installer_sha256 = std::move(digest);
        }
        return;
    }
}

bool is_registered_install_copy(void)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\KiirooLabs\\Tri_Player", 0,
            KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
    {
        return false;
    }

    DWORD type = 0;
    DWORD size = 0;
    const LSTATUS query_size = RegQueryValueExW(key, L"InstallDir", nullptr, &type, nullptr, &size);
    if (query_size != ERROR_SUCCESS || type != REG_SZ || size < sizeof(wchar_t) ||
        size > 32768U * sizeof(wchar_t))
    {
        RegCloseKey(key);
        return false;
    }

    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1U, L'\0');
    const LSTATUS query_value = RegQueryValueExW(key, L"InstallDir", nullptr, &type,
        reinterpret_cast<BYTE*>(buffer.data()), &size);
    RegCloseKey(key);
    if (query_value != ERROR_SUCCESS || buffer.front() == L'\0')
    {
        return false;
    }

    const std::filesystem::path registered_directory(buffer.data());
    const std::filesystem::path executable_directory = app_paths::executable_directory();
    std::error_code error;
    const bool same_directory = std::filesystem::equivalent(
        registered_directory, executable_directory, error);
    return !error && same_directory;
}

Snapshot build_release_snapshot(const Json& releases)
{
    Snapshot result;
    result.current_version = TRI_PLAYER_VERSION_STRING;
    result.current_channel = TRI_PLAYER_CHANNEL_STRING;
    result.installed_copy = is_registered_install_copy();

    SemanticVersion current_version;
    if (!parse_semantic_version(result.current_version, current_version))
    {
        result.status = Status::Error;
        result.message = "This build contains an invalid application version, so updates cannot be compared.";
        return result;
    }

    if (!releases.is_array())
    {
        result.status = Status::Error;
        result.message = "GitHub returned release data in an unexpected format.";
        return result;
    }

    bool found_compatible_release = false;
    bool found_newer_release = false;
    SemanticVersion selected_version;
    Json selected_release;
    bool selected_is_prerelease = false;

    for (const Json& release : releases)
    {
        if (!release.is_object())
        {
            continue;
        }

        const auto draft = release.find("draft");
        const auto prerelease = release.find("prerelease");
        if (draft == release.end() || !draft->is_boolean() ||
            prerelease == release.end() || !prerelease->is_boolean() ||
            draft->get<bool>())
        {
            continue;
        }

        const std::string tag = json_string(release, "tag_name");
        SemanticVersion parsed_version;
        if (tag.empty() || !parse_semantic_version(tag, parsed_version))
        {
            continue;
        }

        const bool github_prerelease = prerelease->get<bool>();
        const bool is_prerelease = github_prerelease || !parsed_version.prerelease.empty();
        if (result.current_channel == "stable" && is_prerelease)
        {
            continue;
        }

        found_compatible_release = true;
        if (compare_versions(parsed_version, current_version) <= 0)
        {
            continue;
        }

        const int comparison = found_newer_release
            ? compare_versions(parsed_version, selected_version)
            : 1;
        const bool prefer_stable_tie = comparison == 0 && selected_is_prerelease && !is_prerelease;
        if (!found_newer_release || comparison > 0 || prefer_stable_tie)
        {
            selected_version = std::move(parsed_version);
            selected_release = release;
            selected_is_prerelease = is_prerelease;
            found_newer_release = true;
        }
    }

    if (!found_compatible_release)
    {
        result.status = Status::NoCompatibleRelease;
        result.message = result.current_channel == "stable"
            ? "No compatible stable releases were found on GitHub."
            : "No compatible releases were found on GitHub.";
        return result;
    }

    result.last_checked_utc = format_utc_time(current_unix_time());
    if (!found_newer_release)
    {
        result.status = Status::UpToDate;
        result.message = "You're running the newest compatible Tri_Player release.";
        return result;
    }

    result.status = Status::UpdateAvailable;
    result.available_version = json_string(selected_release, "tag_name");
    if (!result.available_version.empty() && result.available_version.front() == 'v')
    {
        result.available_version.erase(result.available_version.begin());
    }
    result.available_channel = selected_is_prerelease ? "beta" : "stable";
    result.release_date = json_string(selected_release, "published_at");
    result.release_notes = truncate_release_notes(json_string(selected_release, "body"));
    result.release_url = safe_release_url(json_string(selected_release, "html_url"));
    read_installer_asset(selected_release, json_string(selected_release, "tag_name"), result);
    result.message = "A newer compatible Tri_Player release is available.";
    return result;
}

std::string status_name(Status status)
{
    switch (status)
    {
        case Status::UpToDate: return "up_to_date";
        case Status::UpdateAvailable: return "update_available";
        case Status::NoCompatibleRelease: return "no_compatible_release";
        default: return "not_cached";
    }
}

Status parse_cached_status(const std::string& value)
{
    if (value == "up_to_date") return Status::UpToDate;
    if (value == "update_available") return Status::UpdateAvailable;
    if (value == "no_compatible_release") return Status::NoCompatibleRelease;
    return Status::NotChecked;
}

void save_cache(const Snapshot& snapshot, std::int64_t checked_at)
{
    try
    {
        Json cache = {
            {"schema_version", 2},
            {"current_version", snapshot.current_version},
            {"current_channel", snapshot.current_channel},
            {"status", status_name(snapshot.status)},
            {"available_version", snapshot.available_version},
            {"available_channel", snapshot.available_channel},
            {"release_date", snapshot.release_date},
            {"release_notes", snapshot.release_notes},
            {"release_url", snapshot.release_url},
            {"installer_available", snapshot.installer_available},
            {"installer_download_supported", snapshot.installer_download_supported},
            {"installer_download_url", snapshot.installer_download_url},
            {"installer_sha256", snapshot.installer_sha256},
            {"installer_size", snapshot.installer_size},
            {"message", snapshot.message},
            {"checked_at_unix", checked_at}
        };

        const std::filesystem::path path = app_paths::user_data_file("update_check.json");
        std::filesystem::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (file)
        {
            file << cache.dump(2);
        }
    }
    catch (...)
    {
    }
}

void load_cache(void)
{
    try
    {
        const std::filesystem::path path = app_paths::user_data_file("update_check.json");
        std::error_code file_size_error;
        const std::uintmax_t cache_size = std::filesystem::file_size(path, file_size_error);
        if (file_size_error || cache_size > 65536U)
        {
            return;
        }

        std::ifstream file(path, std::ios::binary);
        if (!file)
        {
            return;
        }

        const Json cache = Json::parse(file);
        if (!cache.is_object() || cache.value("schema_version", 0) != 2 ||
            json_string(cache, "current_version") != TRI_PLAYER_VERSION_STRING ||
            json_string(cache, "current_channel") != TRI_PLAYER_CHANNEL_STRING)
        {
            return;
        }

        Snapshot loaded;
        loaded.status = parse_cached_status(json_string(cache, "status"));
        if (loaded.status != Status::UpToDate && loaded.status != Status::UpdateAvailable &&
            loaded.status != Status::NoCompatibleRelease)
        {
            return;
        }

        loaded.current_version = TRI_PLAYER_VERSION_STRING;
        loaded.current_channel = TRI_PLAYER_CHANNEL_STRING;
        loaded.available_version = json_string(cache, "available_version");
        loaded.available_channel = json_string(cache, "available_channel");
        loaded.release_date = json_string(cache, "release_date");
        loaded.release_notes = json_string(cache, "release_notes");
        loaded.release_url = safe_release_url(json_string(cache, "release_url"));
        loaded.installer_available = json_boolean(cache, "installer_available", false);
        loaded.installer_download_supported = json_boolean(cache, "installer_download_supported", false);
        loaded.installer_download_url = json_string(cache, "installer_download_url");
        loaded.installer_sha256 = json_string(cache, "installer_sha256");
        const auto installer_size = cache.find("installer_size");
        if (installer_size != cache.end() && installer_size->is_number_unsigned())
        {
            loaded.installer_size = installer_size->get<std::uint64_t>();
        }
        else if (installer_size != cache.end() && installer_size->is_number_integer())
        {
            const std::int64_t signed_size = installer_size->get<std::int64_t>();
            if (signed_size > 0)
            {
                loaded.installer_size = static_cast<std::uint64_t>(signed_size);
            }
        }
        loaded.message = json_string(cache, "message");
        const auto checked_at = cache.find("checked_at_unix");
        if (checked_at == cache.end() || !checked_at->is_number_integer())
        {
            return;
        }

        g_last_successful_check = checked_at->get<std::int64_t>();
        loaded.last_checked_utc = format_utc_time(g_last_successful_check);
        loaded.from_cache = true;
        g_snapshot = std::move(loaded);
    }
    catch (...)
    {
    }
}


std::string sha256_to_hex(const std::array<unsigned char, 32>& digest)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.resize(digest.size() * 2U);
    for (std::size_t index = 0; index < digest.size(); ++index)
    {
        result[index * 2U] = digits[(digest[index] >> 4U) & 0x0FU];
        result[index * 2U + 1U] = digits[digest[index] & 0x0FU];
    }
    return result;
}

bool is_x64_pe_file(const wchar_t* path)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    IMAGE_DOS_HEADER dos_header{};
    DWORD bytes_read = 0;
    bool valid = ReadFile(file, &dos_header, sizeof(dos_header), &bytes_read, nullptr) &&
        bytes_read == sizeof(dos_header) && dos_header.e_magic == IMAGE_DOS_SIGNATURE &&
        dos_header.e_lfanew > 0 && dos_header.e_lfanew < 1024 * 1024;

    if (valid)
    {
        LARGE_INTEGER offset{};
        offset.QuadPart = dos_header.e_lfanew;
        valid = SetFilePointerEx(file, offset, nullptr, FILE_BEGIN) != FALSE;
    }

    DWORD signature = 0;
    WORD machine = 0;
    if (valid)
    {
        valid = ReadFile(file, &signature, sizeof(signature), &bytes_read, nullptr) &&
            bytes_read == sizeof(signature) && signature == IMAGE_NT_SIGNATURE;
    }
    if (valid)
    {
        valid = ReadFile(file, &machine, sizeof(machine), &bytes_read, nullptr) &&
            bytes_read == sizeof(machine) && machine == IMAGE_FILE_MACHINE_AMD64;
    }

    CloseHandle(file);
    return valid;
}

bool download_installer_asset(const Snapshot& metadata, std::filesystem::path& output_path,
                              std::string& error)
{
    if (!metadata.installer_available || !metadata.installer_download_supported ||
        metadata.installer_download_url.empty() || metadata.installer_sha256.size() != 64U ||
        metadata.installer_size == 0 || metadata.installer_size > kMaximumInstallerBytes)
    {
        error = "This release does not provide a verifiable Windows installer asset.";
        return false;
    }

    constexpr std::string_view url_prefix = "https://github.com";
    const std::string expected_url =
        "https://github.com/KiirooLabs/Tri_Player/releases/download/v" +
        metadata.available_version + "/" + kInstallerAssetName;
    if (metadata.installer_download_url != expected_url ||
        metadata.installer_download_url.rfind(url_prefix.data(), 0) != 0)
    {
        error = "The installer download URL does not match the expected Tri_Player release asset.";
        return false;
    }

    const std::wstring request_path = widen_ascii(
        metadata.installer_download_url.substr(url_prefix.size()));
    std::wstring user_agent = L"Tri_Player-Updater/";
    user_agent += widen_ascii(TRI_PLAYER_VERSION_STRING);

    WinHttpHandle session(WinHttpOpen(user_agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.get())
    {
        error = "Could not initialize the installer download client (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }
    WinHttpSetTimeouts(session.get(), 5000, 10000, 10000, 10000);

    WinHttpHandle connection(WinHttpConnect(session.get(), L"github.com",
                                             INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection.get())
    {
        error = "Could not connect to GitHub to download the installer (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }

    WinHttpHandle request(WinHttpOpenRequest(connection.get(), L"GET", request_path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request.get())
    {
        error = "Could not create the installer download request (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }

    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr))
    {
        error = "The installer download request failed (WinHTTP error " +
            std::to_string(GetLastError()) + "). Check your network, firewall, or proxy settings.";
        return false;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX))
    {
        error = "GitHub responded, but the installer download status could not be read (WinHTTP error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }
    if (status_code != 200)
    {
        error = "GitHub returned HTTP " + std::to_string(status_code) +
            " while downloading the installer.";
        return false;
    }

    wchar_t temporary_file[MAX_PATH + 1]{};
    wchar_t temporary_directory[MAX_PATH + 1]{};
    const DWORD temporary_directory_length = GetTempPathW(
        static_cast<DWORD>(std::size(temporary_directory)), temporary_directory);
    if (temporary_directory_length == 0 || temporary_directory_length >= std::size(temporary_directory) ||
        GetTempFileNameW(temporary_directory, L"TPU", 0, temporary_file) == 0)
    {
        error = "Could not create a temporary file for the downloaded installer (Windows error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }

    HANDLE output_file = CreateFileW(temporary_file, GENERIC_WRITE, 0, nullptr,
        TRUNCATE_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (output_file == INVALID_HANDLE_VALUE)
    {
        const DWORD file_error = GetLastError();
        DeleteFileW(temporary_file);
        error = "Could not open the temporary installer file (Windows error " +
            std::to_string(file_error) + ").";
        return false;
    }

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_length = 0;
    DWORD result_length = 0;
    std::vector<unsigned char> hash_object;
    NTSTATUS crypto_status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                                           nullptr, 0);
    if (crypto_status == 0)
    {
        crypto_status = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length), &result_length, 0);
    }
    if (crypto_status == 0 && object_length > 0)
    {
        hash_object.resize(object_length);
        crypto_status = BCryptCreateHash(algorithm, &hash, hash_object.data(), object_length,
                                          nullptr, 0, 0);
    }
    if (crypto_status != 0 || !hash)
    {
        CloseHandle(output_file);
        DeleteFileW(temporary_file);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        error = "Could not initialize SHA-256 verification for the installer (code " +
            std::to_string(static_cast<unsigned long>(crypto_status)) + ").";
        return false;
    }

    std::array<unsigned char, 64U * 1024U> buffer{};
    std::uint64_t downloaded = 0;
    bool succeeded = true;
    for (;;)
    {
        if (g_download_cancel_requested.load())
        {
            error = "The installer download was cancelled.";
            succeeded = false;
            break;
        }

        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.get(), &available))
        {
            error = "Could not read the installer download (WinHTTP error " +
                std::to_string(GetLastError()) + ").";
            succeeded = false;
            break;
        }
        if (available == 0)
        {
            break;
        }

        DWORD read = 0;
        const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(available, buffer.size()));
        if (!WinHttpReadData(request.get(), buffer.data(), requested, &read))
        {
            error = "The installer download was interrupted (WinHTTP error " +
                std::to_string(GetLastError()) + ").";
            succeeded = false;
            break;
        }
        if (read == 0)
        {
            break;
        }
        if (downloaded + read > metadata.installer_size || downloaded + read > kMaximumInstallerBytes)
        {
            error = "The downloaded installer is larger than the size reported by GitHub.";
            succeeded = false;
            break;
        }

        DWORD written = 0;
        if (!WriteFile(output_file, buffer.data(), read, &written, nullptr) || written != read)
        {
            error = "Could not write the downloaded installer to the temporary directory (Windows error " +
                std::to_string(GetLastError()) + ").";
            succeeded = false;
            break;
        }
        crypto_status = BCryptHashData(hash, buffer.data(), read, 0);
        if (crypto_status != 0)
        {
            error = "Could not calculate the installer SHA-256 digest (code " +
                std::to_string(static_cast<unsigned long>(crypto_status)) + ").";
            succeeded = false;
            break;
        }

        downloaded += read;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_shutdown_requested)
            {
                g_snapshot.installer_downloaded_bytes = downloaded;
            }
        }
    }

    if (succeeded && downloaded != metadata.installer_size)
    {
        error = "The installer download is incomplete. Expected " +
            std::to_string(metadata.installer_size) + " bytes but received " +
            std::to_string(downloaded) + " bytes.";
        succeeded = false;
    }

    std::array<unsigned char, 32> digest{};
    if (succeeded)
    {
        crypto_status = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
        if (crypto_status != 0)
        {
            error = "Could not finalize installer SHA-256 verification (code " +
                std::to_string(static_cast<unsigned long>(crypto_status)) + ").";
            succeeded = false;
        }
    }

    if (succeeded && sha256_to_hex(digest) != metadata.installer_sha256)
    {
        error = "The downloaded installer failed SHA-256 verification. The file has been discarded.";
        succeeded = false;
    }

    if (succeeded && !FlushFileBuffers(output_file))
    {
        error = "Could not flush the verified installer to disk (Windows error " +
            std::to_string(GetLastError()) + ").";
        succeeded = false;
    }

    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(output_file);

    if (!succeeded)
    {
        DeleteFileW(temporary_file);
        return false;
    }

    if (!is_x64_pe_file(temporary_file))
    {
        DeleteFileW(temporary_file);
        error = "The downloaded setup executable is not a valid Windows x64 application. The file has been discarded.";
        return false;
    }

    std::filesystem::path final_path(temporary_file);
    final_path.replace_extension(L".exe");
    if (!MoveFileExW(temporary_file, final_path.c_str(), MOVEFILE_WRITE_THROUGH))
    {
        const DWORD move_error = GetLastError();
        DeleteFileW(temporary_file);
        error = "The verified installer could not be finalized in the temporary directory (Windows error " +
            std::to_string(move_error) + ").";
        return false;
    }

    output_path = std::move(final_path);
    return true;
}

void installer_download_worker_main(void)
{
    Snapshot metadata;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        metadata = g_snapshot;
    }

    std::filesystem::path installer_path;
    std::string error;
    const bool downloaded = download_installer_asset(metadata, installer_path, error);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_shutdown_requested)
    {
        if (downloaded)
        {
            std::error_code cleanup_error;
            std::filesystem::remove(installer_path, cleanup_error);
        }
        return;
    }

    if (downloaded)
    {
        if (!g_downloaded_installer_path.empty())
        {
            std::error_code cleanup_error;
            std::filesystem::remove(g_downloaded_installer_path, cleanup_error);
        }
        g_downloaded_installer_path = std::move(installer_path);
        g_snapshot.status = Status::InstallerReady;
        g_snapshot.message = "The installer downloaded successfully and its SHA-256 digest was verified.";
        app_log("update", "Downloaded and verified installer for %s", metadata.available_version.c_str());
    }
    else
    {
        g_snapshot.status = Status::DownloadError;
        g_snapshot.message = error.empty() ? "The installer download failed." : std::move(error);
        g_snapshot.installer_downloaded_bytes = 0;
        app_log("update", "Installer download failed: %s", g_snapshot.message.c_str());
    }
}

void worker_main(void)
{
    Snapshot result;
    result.current_version = TRI_PLAYER_VERSION_STRING;
    result.current_channel = TRI_PLAYER_CHANNEL_STRING;

    try
    {
        app_log("update", "Checking GitHub releases for Tri_Player %s (%s)",
                TRI_PLAYER_VERSION_STRING, TRI_PLAYER_CHANNEL_STRING);
        const HttpResponse response = request_github_releases();
        if (!response.error.empty())
        {
            result.status = Status::Error;
            result.message = response.error;
        }
        else
        {
            const Json releases = Json::parse(response.body);
            result = build_release_snapshot(releases);
        }
    }
    catch (const Json::exception& exception)
    {
        result.status = Status::Error;
        result.message = std::string("GitHub returned invalid release data: ") + exception.what();
    }
    catch (const std::exception& exception)
    {
        result.status = Status::Error;
        result.message = std::string("The update check failed: ") + exception.what();
    }
    catch (...)
    {
        result.status = Status::Error;
        result.message = "The update check failed because of an unexpected error.";
    }

    const bool successful = result.status == Status::UpToDate ||
        result.status == Status::UpdateAvailable || result.status == Status::NoCompatibleRelease;
    const std::int64_t checked_at = current_unix_time();
    if (successful)
    {
        result.last_checked_utc = format_utc_time(checked_at);
        save_cache(result, checked_at);
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_shutdown_requested)
    {
        return;
    }

    if (successful)
    {
        g_last_successful_check = checked_at;
    }
    result.from_cache = false;
    g_snapshot = std::move(result);

    if (g_snapshot.status == Status::UpdateAvailable)
    {
        app_log("update", "Update available: %s (%s)",
                g_snapshot.available_version.c_str(), g_snapshot.available_channel.c_str());
    }
    else if (g_snapshot.status == Status::Error)
    {
        app_log("update", "Update check failed: %s", g_snapshot.message.c_str());
    }
    else
    {
        app_log("update", "Update check completed: %s", g_snapshot.message.c_str());
    }
}

}

void initialize(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_initialized)
    {
        return;
    }

    g_initialized = true;
    g_shutdown_requested = false;
    g_download_cancel_requested.store(false);
    g_install_handoff_requested = false;
    g_downloaded_installer_path.clear();
    g_snapshot = {};
    g_snapshot.current_version = TRI_PLAYER_VERSION_STRING;
    g_snapshot.current_channel = TRI_PLAYER_CHANNEL_STRING;
    load_cache();
    g_snapshot.installed_copy = is_registered_install_copy();
}

void shutdown(void)
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_shutdown_requested = true;
        g_download_cancel_requested.store(true);
        if (g_worker.joinable())
        {
            worker = std::move(g_worker);
        }
    }

    if (worker.joinable())
    {
        worker.join();
    }

    std::filesystem::path unused_installer;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_install_handoff_requested)
        {
            unused_installer = std::move(g_downloaded_installer_path);
        }
    }
    if (!unused_installer.empty())
    {
        std::error_code cleanup_error;
        std::filesystem::remove(unused_installer, cleanup_error);
    }
}

bool start_check(bool force)
{
    std::thread previous_worker;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown_requested || g_snapshot.status == Status::Checking ||
            g_snapshot.status == Status::DownloadingInstaller ||
            g_snapshot.status == Status::InstallerReady)
        {
            return false;
        }

        const std::int64_t now = current_unix_time();
        const bool has_cached_result = g_snapshot.status == Status::UpToDate ||
            g_snapshot.status == Status::UpdateAvailable ||
            g_snapshot.status == Status::NoCompatibleRelease;
        if (!force && has_cached_result && g_last_successful_check > 0 &&
            now >= g_last_successful_check &&
            now - g_last_successful_check < kCacheLifetimeSeconds)
        {
            g_snapshot.from_cache = true;
            g_snapshot.message = "Showing the last successful check. Select Check Again to query GitHub now.";
            return false;
        }

        if (g_worker.joinable())
        {
            previous_worker = std::move(g_worker);
        }

        const std::string last_checked = g_snapshot.last_checked_utc;
        g_snapshot.status = Status::Checking;
        g_snapshot.current_version = TRI_PLAYER_VERSION_STRING;
        g_snapshot.current_channel = TRI_PLAYER_CHANNEL_STRING;
        g_snapshot.message = "Contacting GitHub to check compatible releases...";
        g_snapshot.last_checked_utc = last_checked;
        g_snapshot.from_cache = false;
    }

    if (previous_worker.joinable())
    {
        previous_worker.join();
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown_requested)
        {
            return false;
        }
        try
        {
            g_worker = std::thread(worker_main);
        }
        catch (const std::exception& exception)
        {
            g_snapshot.status = Status::Error;
            g_snapshot.message = std::string("Could not start the update-check worker: ") + exception.what();
            app_log("update", "%s", g_snapshot.message.c_str());
            return false;
        }
        catch (...)
        {
            g_snapshot.status = Status::Error;
            g_snapshot.message = "Could not start the update-check worker.";
            app_log("update", "%s", g_snapshot.message.c_str());
            return false;
        }
    }

    return true;
}


bool start_installer_download(void)
{
    std::thread previous_worker;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown_requested ||
            (g_snapshot.status != Status::UpdateAvailable && g_snapshot.status != Status::DownloadError) ||
            !g_snapshot.installed_copy || !g_snapshot.installer_available ||
            !g_snapshot.installer_download_supported || g_snapshot.installer_download_url.empty() ||
            g_snapshot.installer_size == 0 || g_snapshot.installer_size > kMaximumInstallerBytes)
        {
            return false;
        }
        if (g_worker.joinable())
        {
            previous_worker = std::move(g_worker);
        }
        g_download_cancel_requested.store(false);
        g_snapshot.status = Status::DownloadingInstaller;
        g_snapshot.installer_downloaded_bytes = 0;
        g_snapshot.message = "Downloading the version-specific installer from GitHub...";
        app_log("update", "Downloading installer for %s (%llu bytes)",
            g_snapshot.available_version.c_str(),
            static_cast<unsigned long long>(g_snapshot.installer_size));
    }

    if (previous_worker.joinable())
    {
        previous_worker.join();
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown_requested)
        {
            return false;
        }
        try
        {
            g_worker = std::thread(installer_download_worker_main);
        }
        catch (const std::exception& exception)
        {
            g_snapshot.status = Status::DownloadError;
            g_snapshot.message = std::string("Could not start the installer download worker: ") + exception.what();
            app_log("update", "%s", g_snapshot.message.c_str());
            return false;
        }
        catch (...)
        {
            g_snapshot.status = Status::DownloadError;
            g_snapshot.message = "Could not start the installer download worker.";
            app_log("update", "%s", g_snapshot.message.c_str());
            return false;
        }
    }
    return true;
}

void cancel_installer_download(void)
{
    g_download_cancel_requested.store(true);
    app_log("update", "Installer download cancellation requested");
}

bool launch_installer_and_exit(void)
{
    std::filesystem::path installer_path;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown_requested || g_snapshot.status != Status::InstallerReady ||
            !g_snapshot.installed_copy || g_downloaded_installer_path.empty())
        {
            return false;
        }
        installer_path = g_downloaded_installer_path;
    }

    std::wstring command_line = L"\"" + installer_path.wstring() + L"\" /TRIPLAYERUPDATE";
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    PROCESS_INFORMATION process_info{};
    const std::wstring working_directory = installer_path.parent_path().wstring();
    if (!CreateProcessW(installer_path.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
            CREATE_UNICODE_ENVIRONMENT, nullptr, working_directory.c_str(),
            &startup_info, &process_info))
    {
        const DWORD process_error = GetLastError();
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.status = Status::InstallerReady;
        g_snapshot.message = "The verified installer could not be started (Windows error " +
            std::to_string(process_error) + "). The downloaded file has been kept so you can retry.";
        app_log("update", "%s", g_snapshot.message.c_str());
        return false;
    }

    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_install_handoff_requested = true;
        g_snapshot.message = "The verified installer has started. Tri_Player is shutting down.";
    }
    app_log("update", "Launched verified installer and requested orderly application shutdown");
    return true;
}

bool install_handoff_requested(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_install_handoff_requested;
}

Snapshot get_snapshot(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_snapshot;
}

}
