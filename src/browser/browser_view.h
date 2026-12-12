/*
 * browser/browser_view.h - Browser panel state, UI interaction, and presentation.
 *
 * DESIGN / WHY THE VIEW IS NOT THE BROWSER ENGINE
 * -----------------------------------------------
 * The page runs in a dedicated Chrome process. This module owns the Tri_Player
 * presentation and input layer, while chrome_launcher owns the native process,
 * cdp_client owns DevTools/network commands, and browser_capture owns pixels/GL
 * textures. Keeping those responsibilities apart prevents an ImGui panel from
 * owning process handles, WebSocket lifetimes, or capture-thread synchronization.
 * The same view can therefore be presented on desktop, desktop-fullscreen, or the
 * VR quad without duplicating browser control logic. The in-app VR keyboard temporarily
 * draws on that same quad, inheriting its physical window scale and controller ray.
 *
 * TYPES
 * -----
 * BrowserBookmark stores a website title and URL. These are persistent site
 * bookmarks and are intentionally separate from the media-folder explorer list.
 * BrowserRenderSurface tells the view which presentation surface is drawing it;
 * use the correct value so sizing/input/render decisions match desktop, fullscreen,
 * or VR presentation.
 *
 * OPEN / CLOSE / VISIBILITY
 * -------------------------
 * browser_view_open()
 *   Opens the Browser panel using the existing primary Chrome page/session.
 *
 * browser_view_open_url(url)
 *   Opens the panel and navigates the existing page. If Chrome/CDP is still
 *   starting, the URL is queued until the page is ready rather than dropping the
 *   navigation request or starting a second browser instance.
 *
 * browser_view_close()
 *   Closes the panel presentation without treating a normal panel close as a
 *   request to terminate the dedicated Chrome process or disconnect devices.
 *
 * browser_view_set_capture_visible(visible)
 *   Communicates whether a desktop/VR Browser surface is actually visible. Capture
 *   streaming should be enabled only while visible to avoid unnecessary decoding,
 *   frame transfer, and texture upload when no one can see the page.
 *
 * browser_view_shutdown()
 *   Marks the view unavailable during app teardown so late worker callbacks cannot
 *   schedule new UI interaction against destroyed state.
 *
 * browser_view_notify_chrome_closed()
 *   Thread-safe notification from the Chrome/CDP worker that the native window has
 *   closed. It lets the UI update its state without doing UI work on that worker.
 *
 * STATE QUERIES
 * -------------
 * browser_view_is_open() reports whether the Chrome/CDP session exists;
 * browser_view_is_panel_visible() reports whether its UI panel is visible;
 * browser_view_is_page_fullscreen() reports website-requested fullscreen mode;
 * browser_view_has_input_focus() tells
 * the app whether Browser input currently owns keyboard/text focus.
 *
 * DRAWING AND NATIVE WINDOW PLACEMENT
 * ----------------------------------
 * browser_view_draw(size, surface)
 *   Draws the normal Browser panel, including its toolbar and captured page, for
 *   the requested desktop or VR surface dimensions.
 *
 * browser_view_vr_keyboard_active() and browser_view_vr_keyboard_draw(width, height)
 *   Present the in-app VR text keyboard on the existing Browser quad. Its dimensions
 *   follow that window's existing scale; placement and distance are handled by vr_ui.
 *
 * browser_view_draw_fullscreen(screen_pos, size)
 *   Draws only the page capture over the desktop viewport while the website's own
 *   fullscreen mode is active; the Browser toolbar is omitted.
 *
 * browser_view_set_page_fullscreen(fullscreen)
 *   Updates the view's tracked website-fullscreen state. This is not the same as
 *   toggling Tri_Player's desktop window fullscreen mode.
 *
 * browser_view_sync_chrome_behind(host_window)
 *   Keeps the native Chrome window positioned/sized immediately behind the host
 *   Tri_Player window. This native-window arrangement is what makes the captured
 *   Chrome page feel embedded without embedding Chromium into the app.
 *
 * WORKER-TO-UI STATUS AND BOOKMARKS
 * --------------------------------
 * browser_view_set_connection_status(), browser_view_set_current_url(), and
 * browser_view_set_current_title() publish CDP/Chrome status for the view. They
 * are intended for worker notifications; they do not perform navigation.
 *
 * browser_view_get_bookmarks() returns the stored website bookmark list.
 * browser_view_is_current_url_bookmarked() checks the displayed page; 
 * browser_view_toggle_current_bookmark() adds/removes that URL; and
 * browser_view_remove_bookmark(url) removes a specific saved URL.
 * browser_view_set_bookmark_icons() and browser_view_set_navigation_icons() pass
 * existing app-owned GL textures into the toolbar. The view borrows those texture
 * IDs; resource lifetime remains with the UI resource loader.
 *
 * THREADING / OWNERSHIP
 * --------------------
 * UI drawing belongs to the UI/render thread. Worker-originated notifications must
 * remain safe during teardown. Capture visibility is an explicit input: do not infer
 * it solely from whether Chrome is running, because a hidden Browser should not
 * continue streaming just because its process is alive.
 */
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

void browser_view_open(void);
void browser_view_open_url(const std::string& url);
void browser_view_close(void);
void browser_view_hide(void);
void browser_view_set_capture_visible(bool visible);
void browser_view_shutdown(void);
void browser_view_clear_manga_cache(void);
void browser_view_notify_chrome_closed(void);
bool browser_view_is_open(void);
bool browser_view_is_panel_visible(void);
bool browser_view_vr_manga_auto_view_active(void);
bool browser_view_vr_manga_reader_owns_current_image(void);
bool browser_view_vr_manga_page_ready(void);
bool browser_view_vr_click_manga_page_quadrant(int direction);
bool browser_view_is_page_fullscreen(void);
bool browser_view_has_input_focus(void);
bool browser_view_vr_keyboard_active(void);
void browser_view_vr_keyboard_draw(float width, float height);
void browser_view_update(void);
void browser_view_draw(ImVec2 size, BrowserRenderSurface surface = BrowserRenderSurface::Desktop);
void browser_view_sync_chrome_behind(void* host_window);
void browser_view_draw_fullscreen(ImVec2 screen_pos, ImVec2 size);
void browser_view_set_page_fullscreen(bool fullscreen);
void browser_view_set_connection_status(const char* status);
void browser_view_set_current_url(const char* url);
void browser_view_set_current_title(const char* title);

std::vector<BrowserBookmark> browser_view_get_bookmarks(void);

bool browser_view_is_current_url_bookmarked(void);
void browser_view_toggle_current_bookmark(void);
void browser_view_remove_bookmark(const std::string& url);
void browser_view_set_bookmark_icons(unsigned int unbookmarked_texture,
                                     unsigned int bookmarked_texture);
void browser_view_set_navigation_icons(unsigned int back_texture,
                                       unsigned int forward_texture,
                                       unsigned int refresh_texture);

#endif
