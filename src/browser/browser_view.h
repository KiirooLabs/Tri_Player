#ifndef TRI_PLAYER_BROWSER_VIEW_H
#define TRI_PLAYER_BROWSER_VIEW_H

#include "imgui.h"

#include <string>
#include <vector>

struct BrowserBookmark
{
    std::string title;
    std::string url;
};

enum class BrowserRenderSurface
{
    Desktop,
    DesktopFullscreen,
    VR
};

// Browser panel state and drawing.
void browser_view_open(void);
// Open the Browser panel and navigate the existing primary Chrome page to url.
// If Chrome/CDP is still starting, the URL is queued until the page is ready.
void browser_view_open_url(const std::string& url);
void browser_view_close(void);
// Enable screencast only while a desktop or VR Browser surface is actually visible.
void browser_view_set_capture_visible(bool visible);
// Marks the view closed and prevents any late UI interaction during app teardown.
void browser_view_shutdown(void);
// Thread-safe notification used when the Chrome process/window closes.
void browser_view_notify_chrome_closed(void);
bool browser_view_is_open(void);
bool browser_view_is_page_fullscreen(void);
bool browser_view_has_input_focus(void);
void browser_view_draw(ImVec2 size, BrowserRenderSurface surface = BrowserRenderSurface::Desktop);
// Called from the desktop frame loop to keep the native Chrome window
// positioned immediately behind the Tri_Player window.
void browser_view_sync_chrome_behind(void* host_window);
// Draw only the captured page over the entire desktop viewport while the
// website's own fullscreen mode is active. The Browser toolbar is omitted.
void browser_view_draw_fullscreen(ImVec2 screen_pos, ImVec2 size);
void browser_view_set_page_fullscreen(bool fullscreen);

// Thread-safe status hooks used by the Chrome/CDP worker.
void browser_view_set_connection_status(const char* status);
void browser_view_set_current_url(const char* url);
void browser_view_set_current_title(const char* title);

// Persistent website bookmarks, separate from the file-explorer folder list.
std::vector<BrowserBookmark> browser_view_get_bookmarks(void);
bool browser_view_is_current_url_bookmarked(void);
void browser_view_toggle_current_bookmark(void);
void browser_view_remove_bookmark(const std::string& url);

// Reuse the application's existing bookmark star PNG textures in the Browser toolbar.
void browser_view_set_bookmark_icons(unsigned int unbookmarked_texture,
                                     unsigned int bookmarked_texture);
void browser_view_set_navigation_icons(unsigned int back_texture,
                                       unsigned int forward_texture,
                                       unsigned int refresh_texture);

#endif
