/*
 * browser/browser_capture.h - Backend-selection and texture handoff for Browser capture.
 *
 * DESIGN / WHY CAPTURE IS ITS OWN MODULE
 * -------------------------------------
 * Chrome is a separate native process, not an embedded rendering engine. This
 * module turns its page into a texture that the desktop and VR UI can display.
 * Capture is intentionally separate from Browser navigation/UI and from the
 * Windows-specific WGC implementation: the app prefers Windows.Graphics.Capture
 * when available but retains CDP JPEG decoding as a fallback. That lets browser
 * control stay functional on machines where WGC cannot start, and avoids binding
 * the UI to one capture technology.
 *
 * LIFECYCLE / STREAM CONTROL
 * -------------------------
 * browser_capture_start(chrome_window)
 *   Selects and starts the available capture backend for the Chrome HWND. Returns
 *   whether a backend could be started; check browser_capture_is_using_wgc() to
 *   know which route is active.
 *
 * browser_capture_request_stop_stream()
 *   Requests asynchronous stream shutdown. Use when the Browser surface becomes
 *   hidden; this avoids making a UI visibility toggle wait for a capture worker.
 *
 * browser_capture_stop_stream()
 *   Completes/stops the active stream and its worker-side resources. This is the
 *   explicit stop path when synchronization is required.
 *
 * browser_capture_shutdown()
 *   Releases the capture subsystem completely during application teardown.
 *
 * browser_capture_stream_is_running() / browser_capture_is_using_wgc()
 *   Report stream state and active backend for UI status checks.
 *
 * FRAME INPUT AND OUTPUT
 * ----------------------
 * browser_capture_submit_jpeg_base64(encoded_jpeg)
 *   Accepts a CDP screencast JPEG payload when the JPEG fallback is active. The
 *   payload is handed to the decoder path; do not call this for WGC frames.
 *
 * browser_capture_set_page_viewport(css_width, css_height, device_pixel_ratio)
 *   Supplies Chrome's real page viewport metrics so capture cropping/scaling can
 *   exclude browser chrome and align pixels with the page content.
 *
 * browser_capture_update()
 *   Runs on the current OpenGL-context thread once per application frame. It takes
 *   the newest decoded/captured frame and uploads it to the shared GL texture. This
 *   is deliberately separated from capture/decode workers because GL context use
 *   must remain on the render thread.
 *
 * browser_capture_texture(width, height)
 *   Returns the current texture ID and reports its dimensions. The returned GL
 *   object is owned by this module; callers should bind/draw it, not delete it.
 *
 * THREADING RULE
 * --------------
 * Worker threads produce frames; only the GL/context thread uploads or consumes
 * the texture. A latest-frame handoff is preferred over an unbounded frame queue
 * so a slow renderer drops stale images rather than building latency over time.
 */
#ifndef TRI_PLAYER_BROWSER_CAPTURE_H
#define TRI_PLAYER_BROWSER_CAPTURE_H

#include <string>

bool browser_capture_start(void* chrome_window);
void browser_capture_request_stop_stream(void);
void browser_capture_stop_stream(void);
void browser_capture_shutdown(void);
bool browser_capture_stream_is_running(void);
bool browser_capture_is_using_wgc(void);

void browser_capture_submit_jpeg_base64(const std::string& encoded_jpeg);
void browser_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio);

void browser_capture_update(void);
unsigned int browser_capture_texture(int* width, int* height);

#endif
