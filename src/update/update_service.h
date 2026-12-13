#ifndef UPDATE_UPDATE_SERVICE_H
#define UPDATE_UPDATE_SERVICE_H

#include <cstdint>
#include <string>

namespace update_service
{

enum class Status
{
    NotChecked,
    Checking,
    UpToDate,
    UpdateAvailable,
    NoCompatibleRelease,
    Error,
    DownloadingInstaller,
    InstallerReady,
    DownloadError
};

struct Snapshot
{
    Status status = Status::NotChecked;
    std::string current_version;
    std::string current_channel;
    std::string available_version;
    std::string available_channel;
    std::string release_date;
    std::string release_notes;
    std::string release_url;
    std::string message;
    std::string last_checked_utc;
    bool installer_available = false;
    bool installer_download_supported = false;
    bool installed_copy = false;
    std::string installer_download_url;
    std::string installer_sha256;
    std::uint64_t installer_size = 0;
    std::uint64_t installer_downloaded_bytes = 0;
    bool from_cache = false;
};

void initialize(void);
void shutdown(void);
bool start_check(bool force = false);
bool start_installer_download(void);
void cancel_installer_download(void);
bool launch_installer_and_exit(void);
bool install_handoff_requested(void);
Snapshot get_snapshot(void);

}

#endif
