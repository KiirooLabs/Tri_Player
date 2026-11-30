/*
 * browser/browser_wgc_capture.h - Windows.Graphics.Capture implementation for Chrome.
 *
 * DESIGN / WHY THIS IS A SEPARATE BACKEND
 * --------------------------------------
 * WGC is a Windows-specific way to capture the native Chrome window. It is kept
 * behind its own narrow interface so browser_capture can prefer it without making
 * the Browser view or CDP client depend on WinRT capture types. The application
 * can therefore retain its CDP JPEG/WIC fallback when WGC is unavailable.
 *
 * BrowserWgcFrame
 *   One completed capture: width/height, BGRA pixel bytes, capture timestamp, and
 *   CPU copy/crop timing. Pixel storage belongs to the frame object after transfer.
 *
 * PUBLIC FUNCTIONS
 * ----------------
 * browser_wgc_capture_start(chrome_window)
 *   Creates the WGC capture session for Chrome's top-level HWND and waits only for
 *   startup readiness. It does not wait for every future frame to be captured.
 *
 * browser_wgc_capture_request_stop() / browser_wgc_capture_stop()
 *   Request worker shutdown, then complete it/join as required. Keep blocking stop
 *   work out of a latency-sensitive UI visibility callback when request-stop is
 *   sufficient.
 *
 * browser_wgc_capture_is_running()
 *   Reports whether the WGC capture worker/session is active.
 *
 * browser_wgc_capture_set_page_viewport(css_width, css_height, dpr)
 *   Supplies Chrome's measured CSS viewport and device-pixel ratio. WGC captures
 *   the top-level window, so these values are used to crop away tabs/toolbars and
 *   retain just the web page content at the correct physical-pixel scale.
 *
 * browser_wgc_capture_take_latest(frame)
 *   Transfers the newest complete frame to the caller without copying its pixel
 *   vector. It is a latest-frame slot, not a history queue: stale frames are
 *   replaced so capture cannot create an ever-growing display delay.
 *
 * browser_wgc_capture_last_error()
 *   Returns the last WGC startup/capture error text for diagnostics.
 *
 * THREADING RULE
 * --------------
 * Frame acquisition and CPU crop happen on the capture worker. OpenGL upload is
 * performed by browser_capture on the GL-context thread. The non-Windows build
 * provides a stub that reports WGC unavailable, allowing fallback selection.
 */
#ifndef TRI_PLAYER_BROWSER_WGC_CAPTURE_H
#define TRI_PLAYER_BROWSER_WGC_CAPTURE_H

#include <chrono>
#include <cstdint>
#include <vector>

struct BrowserWgcFrame
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bgra;
    std::chrono::steady_clock::time_point captured_at{};
    double copy_ms = 0.0;
};

bool browser_wgc_capture_start(void* chrome_window);
void browser_wgc_capture_request_stop(void);
void browser_wgc_capture_stop(void);
bool browser_wgc_capture_is_running(void);

void browser_wgc_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio);

bool browser_wgc_capture_take_latest(BrowserWgcFrame* frame);
const char* browser_wgc_capture_last_error(void);

#endif
