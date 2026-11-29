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

// Starts a Windows.Graphics.Capture session for the Chrome top-level HWND.
// Startup waits only for the capture session to become ready; frames are
// transferred through a latest-frame slot and uploaded by the GL thread.
bool browser_wgc_capture_start(void* chrome_window);
void browser_wgc_capture_request_stop(void);
void browser_wgc_capture_stop(void);
bool browser_wgc_capture_is_running(void);

// Updates the Chrome page's CSS viewport so the WGC window frame can be
// cropped to the web content, excluding Chrome's tabs and toolbar.
void browser_wgc_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio);

// Transfers the newest complete BGRA frame to the caller without copying it.
bool browser_wgc_capture_take_latest(BrowserWgcFrame* frame);
const char* browser_wgc_capture_last_error(void);

#endif
