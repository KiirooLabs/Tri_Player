/*
 * ai/depth_installer.h - Depth Anything V2 environment installation state.
 *
 * The installer owns a separate Python runtime and model environment under the
 * current user's LocalAppData directory. UI code reads snapshots only; download,
 * environment creation, model verification, and the inference smoke test run in
 * a separate PowerShell process so the render thread remains responsive.
 */
#ifndef TRI_PLAYER_DEPTH_INSTALLER_H
#define TRI_PLAYER_DEPTH_INSTALLER_H

#include <string>

struct DepthInstallerSnapshot
{

    bool installed = false;
    bool installing = false;
    bool failed = false;
    int progress_percent = 0;
    std::string message;
    std::string device;
};

void depth_installer_start(void);
DepthInstallerSnapshot depth_installer_get_snapshot(void);
void depth_installer_shutdown(void) noexcept;

#endif
