#ifndef TRI_PLAYER_CHROME_LAUNCHER_H
#define TRI_PLAYER_CHROME_LAUNCHER_H

#include <string>

// Starts a dedicated Chrome instance using Tri_Player's private profile and a
// loopback-only remote debugging endpoint. The process is owned by a Job object.
bool chrome_launcher_start(std::wstring& error);
void chrome_launcher_shutdown(void);

bool chrome_launcher_is_running(void);
// Returns true while Chrome still owns a visible top-level browser window.
// The CDP worker uses this to detect a user closing the Chrome window even if
// Chrome keeps background helper processes alive.
bool chrome_launcher_has_main_window(void);
// Returns the owned Chrome top-level HWND (non-owning; valid while the session runs).
void* chrome_launcher_get_main_window_handle(void);
void chrome_launcher_bring_to_front(void);
// Keep Chrome at Tri_Player's current desktop position and directly behind its HWND.
// The function never activates Chrome; the explicit Chrome toolbar action may still
// bring it forward until Tri_Player is focused again.
void chrome_launcher_position_behind(void* owner_window, bool match_owner_size);
void chrome_launcher_return_to_app(void);
// Clear Chrome taskbar attention flashing while its page is hosted by Tri_Player.
void chrome_launcher_clear_taskbar_attention(void);

// Adjust the native Chrome window so its webpage viewport matches the requested
// CSS dimensions. The current page viewport and device scale factor are supplied
// from CDP, allowing the outer window frame and Chrome toolbar to be accounted for.
bool chrome_launcher_resize_for_page_viewport(int target_css_width, int target_css_height,
                                              int current_css_width, int current_css_height,
                                              double device_scale_factor);

// Opens a native file picker and stores the selected chrome.exe path in memory.
// The selection is persisted in the later settings/polish phase.
bool chrome_launcher_browse_for_path(void);

std::wstring chrome_launcher_get_chrome_path(void);
std::wstring chrome_launcher_get_profile_directory(void);

#endif
