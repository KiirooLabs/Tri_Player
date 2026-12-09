/*
 * browser/chrome_launcher.h - Dedicated Chrome process, profile, and native-window owner.
 *
 * DESIGN / WHY CHROME RUNS AS A SEPARATE PROCESS
 * ----------------------------------------------
 * Tri_Player uses the user's installed Chrome rather than embedding a Chromium
 * engine. A dedicated process/profile gives the app a controlled DevTools session
 * without taking over the user's everyday Chrome profile, cookies, or open tabs.
 * A loopback-only debugging endpoint keeps remote control local to the machine.
 * This module owns process/window handles; cdp_client owns page commands and events.
 *
 * PROCESS AND PROFILE LIFECYCLE
 * -----------------------------
 * chrome_launcher_start(error)
 *   Resolves the Chrome executable, creates/uses Tri_Player's private user-data
 *   directory, starts the dedicated process with remote debugging enabled, and
 *   places the process under a Windows Job object for lifecycle cleanup.
 *
 * chrome_launcher_shutdown()
 *   Releases the owned process/window session and associated Job resources. Call
 *   after the CDP client has had the opportunity to request graceful browser close.
 *
 * chrome_launcher_is_running() reports whether the launched process is still alive.
 * chrome_launcher_has_main_window() reports whether a visible top-level Chrome
 * window still exists; this is distinct because Chrome helper processes can remain
 * after the user closes the browser window.
 * chrome_launcher_get_main_window_handle() returns a borrowed HWND valid only while
 * the launched session/window remains alive. Do not destroy or retain it past shutdown.
 *
 * WINDOW PRESENTATION
 * -------------------
 * chrome_launcher_bring_to_front() explicitly activates the Chrome window.
 * chrome_launcher_position_behind(owner_window, match_owner_size) aligns Chrome with
 * the Tri_Player host and keeps it directly behind the app without activating it.
 * chrome_launcher_return_to_app() restores Tri_Player as the foreground window.
 * chrome_launcher_clear_taskbar_attention() clears taskbar flashing after Chrome
 * activity has been acknowledged by the hosted Browser UI.
 *
 * VIEWPORT SIZING
 * ---------------
 * chrome_launcher_resize_for_page_viewport(target_css_width, target_css_height,
 * current_css_width, current_css_height, device_scale_factor) adjusts the outer
 * native window so the web page's inner CSS viewport reaches the requested size.
 * It accounts for the non-page window frame/toolbar and current device scale factor;
 * it does not emulate a viewport inside CDP. The optional allow_offscreen_size flag
 * is reserved for explicit VR resolution-grip adjustments; desktop resizing remains
 * constrained to the monitor work area, and the default first-open VR path does not
 * resize Chrome's native window. Explicit VR sizing supports page viewport dimensions
 * up to 8192 pixels per axis.
 *
 * PATH SELECTION
 * -------------
 * chrome_launcher_browse_for_path() opens a native picker and updates the selected
 * chrome.exe path in memory. chrome_launcher_get_chrome_path() returns the selected
 * executable path; chrome_launcher_get_profile_directory() returns the private
 * profile directory used by this app instance. The picker selection is not yet a
 * persistent setting in this phase, so do not describe it as saved across launches.
 *
 * OWNERSHIP RULE
 * --------------
 * The launcher owns process and HWND lifetimes. Treat returned native handles as
 * borrowed and coordinate shutdown with CDP so page-control threads do not outlive
 * the process they are communicating with.
 */
#ifndef TRI_PLAYER_CHROME_LAUNCHER_H
#define TRI_PLAYER_CHROME_LAUNCHER_H

#include <string>


bool chrome_launcher_start(std::wstring& error);
void chrome_launcher_shutdown(void);

bool chrome_launcher_is_running(void);
bool chrome_launcher_has_main_window(void);
void* chrome_launcher_get_main_window_handle(void);
void chrome_launcher_bring_to_front(void);
void chrome_launcher_position_behind(void* owner_window, bool match_owner_size);
void chrome_launcher_return_to_app(void);
void chrome_launcher_clear_taskbar_attention(void);

bool chrome_launcher_resize_for_page_viewport(int target_css_width, int target_css_height,
                                              int current_css_width, int current_css_height,
                                              double device_scale_factor,
                                              bool allow_offscreen_size = false);
bool chrome_launcher_browse_for_path(void);

std::wstring chrome_launcher_get_chrome_path(void);
std::wstring chrome_launcher_get_profile_directory(void);

#endif
