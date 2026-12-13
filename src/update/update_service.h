/*
 * update/update_service.h - Release discovery and in-app installer update API.
 *
 * DESIGN / WHY THE UPDATER IS A SEPARATE SERVICE
 * ----------------------------------------------
 * The Help UI needs release information and progress, but GitHub requests,
 * semantic-version comparison, file downloads, and SHA-256 verification must not
 * run on the render thread. This service owns the worker and publishes copied
 * state through Snapshot so the UI can display progress without owning network
 * or installer resources.
 *
 * STATUS AND SNAPSHOT
 * -------------------
 * Status describes the current operation: checking, up-to-date, update available,
 * no compatible release, error, installer download, ready-to-install, or download
 * error. Snapshot carries the embedded version/channel, selected release metadata,
 * release notes and URL, installer availability/digest/size, downloaded byte count,
 * cache state, and whether the running executable is the registered install copy.
 * Treat get_snapshot() as a read-only point-in-time copy.
 *
 * SERVICE LIFETIME AND RELEASE CHECKS
 * -----------------------------------
 * initialize() loads the current build metadata and any compatible cached result.
 * start_check(force) schedules a background GitHub Releases query. A non-forced
 * request may reuse a recent successful result; force bypasses that cache. Stable
 * builds ignore prereleases, while beta and development builds can see both stable
 * and prerelease releases. shutdown() cancels and joins active work and removes an
 * unused downloaded installer unless an install handoff has already started.
 *
 * INSTALLER DOWNLOAD AND HANDOFF
 * ------------------------------
 * start_installer_download() is available only for a registered installer copy
 * with a compatible release asset and published GitHub SHA-256 digest. The worker
 * downloads the exact setup asset, checks its reported size, x64 PE architecture,
 * and SHA-256 digest, then changes the status to InstallerReady. Cancellation is
 * requested through cancel_installer_download().
 *
 * launch_installer_and_exit() starts the verified installer in update mode and
 * records the handoff so the application can perform its normal orderly shutdown.
 * install_handoff_requested() lets the app loop observe that request. Portable and
 * development copies can inspect releases but are not allowed to start in-app
 * installation; they should direct users to the GitHub release page instead.
 *
 * THREADING CONTRACT
 * ------------------
 * Public operations synchronize shared state internally. Do not retain references
 * into Snapshot or perform blocking network, file, or process work in UI callbacks.
 */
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
