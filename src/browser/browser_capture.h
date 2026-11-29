#ifndef TRI_PLAYER_BROWSER_CAPTURE_H
#define TRI_PLAYER_BROWSER_CAPTURE_H

#include <cstdint>
#include <string>

// Starts the best available capture backend for the Chrome window. WGC is
// preferred; the existing CDP JPEG/WIC path remains the fallback.
bool browser_capture_start(void* chrome_window);
void browser_capture_request_stop_stream(void);
void browser_capture_stop_stream(void);
void browser_capture_shutdown(void);
bool browser_capture_stream_is_running(void);
bool browser_capture_is_using_wgc(void);

// Called by the CDP WebSocket callback only when the JPEG fallback is active.
void browser_capture_submit_jpeg_base64(const std::string& encoded_jpeg);

// Updates the expected Chrome page crop used by WGC (CSS pixels + DPR).
void browser_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio);

// Called on the GL/context thread once per application frame. It uploads only
// the newest frame and returns the shared OpenGL texture for drawing.
void browser_capture_update(void);
unsigned int browser_capture_texture(int* width, int* height);

struct BrowserCaptureDiagnostics
{
    int texture_width = 0;
    int texture_height = 0;
    double decode_ms = 0.0; // WIC decode time or WGC CPU readback/crop time.
    double upload_ms = 0.0;
    double upload_interval_ms = 0.0;
    double frame_age_ms = 0.0;
    std::uint64_t decoded_frames = 0;
    std::uint64_t uploaded_frames = 0;
    bool using_wgc = false;
};

void browser_capture_get_diagnostics(BrowserCaptureDiagnostics* diagnostics);

#endif
