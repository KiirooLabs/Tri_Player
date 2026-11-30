/*
 * Tri_Player - Browser frame capture and texture handoff.
 *
 * Selects the browser capture path, receives frames from Windows Graphics
 * Capture or the CDP JPEG fallback, decodes them, and updates the OpenGL
 * texture used to display the embedded Chrome page.
 *
 * Notes:
 * - Capture/decode work is separated from rendering; OpenGL texture work must
 *   remain on the thread that owns the graphics context.
 * - Windows Graphics Capture is preferred when it is available.
 */
#include "browser/browser_capture.h"

#include "core/log.h"
#include "browser/browser_view.h"
#include "browser/browser_wgc_capture.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <GL/gl.h>

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using Microsoft::WRL::ComPtr;

struct DecodedFrame
{

    int width = 0;
    int height = 0;
    bool bgra = false;

    std::chrono::steady_clock::time_point received_at{};
    std::vector<std::uint8_t> pixels;
};

std::mutex g_mutex;
std::condition_variable g_wake;
std::thread g_decode_thread;

bool g_stop = false;
bool g_has_encoded_frame = false;

std::string g_encoded_frame;
std::chrono::steady_clock::time_point g_encoded_received_at{};
DecodedFrame g_latest_decoded_frame;

bool g_has_decoded_frame = false;
bool g_decode_failure_logged = false;

std::atomic<bool> g_stream_running{false};
std::atomic<bool> g_wgc_backend{false};
GLuint g_texture = 0;

int g_texture_width = 0;
int g_texture_height = 0;

std::atomic<double> g_last_decode_ms{0.0};
std::atomic<double> g_last_upload_ms{0.0};
std::atomic<double> g_last_upload_interval_ms{0.0};
std::atomic<double> g_last_frame_age_ms{0.0};

std::atomic<std::uint64_t> g_decoded_frames{0};
std::atomic<std::uint64_t> g_uploaded_frames{0};
std::chrono::steady_clock::time_point g_previous_upload_time{};

bool decode_base64(const std::string& input, std::vector<std::uint8_t>& output)
{

    static const std::array<signed char, 256> decode_table = []
    {

        std::array<signed char, 256> table{};
        table.fill(-1);

        for (int i = 0; i < 26; ++i)
        {

            table[static_cast<unsigned char>('A' + i)] = static_cast<signed char>(i);
            table[static_cast<unsigned char>('a' + i)] = static_cast<signed char>(i + 26);
        }

        for (int i = 0; i < 10; ++i)
        {

            table[static_cast<unsigned char>('0' + i)] = static_cast<signed char>(i + 52);
        }

        table[static_cast<unsigned char>('+')] = 62;
        table[static_cast<unsigned char>('/')] = 63;

        return table;
    }();

    output.clear();

    if (input.empty() || input.size() > (16u * 1024u * 1024u) || (input.size() % 4u) != 0u)
    {

        return false;
    }

    output.reserve((input.size() / 4u) * 3u);

    for (size_t offset = 0; offset < input.size(); offset += 4u)
    {

        const unsigned char c0 = static_cast<unsigned char>(input[offset]);
        const unsigned char c1 = static_cast<unsigned char>(input[offset + 1u]);
        const unsigned char c2 = static_cast<unsigned char>(input[offset + 2u]);
        const unsigned char c3 = static_cast<unsigned char>(input[offset + 3u]);

        const int a = decode_table[c0];
        const int b = decode_table[c1];
        const bool pad2 = c2 == '=';
        const bool pad3 = c3 == '=';
        const int c = pad2 ? 0 : decode_table[c2];
        const int d = pad3 ? 0 : decode_table[c3];

        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) ||
            ((pad2 || pad3) && offset + 4u != input.size()))
        {

            output.clear();
            return false;
        }

        const std::uint32_t value = (static_cast<std::uint32_t>(a) << 18u) |
                                    (static_cast<std::uint32_t>(b) << 12u) |
                                    (static_cast<std::uint32_t>(c) << 6u) |
                                    static_cast<std::uint32_t>(d);
        output.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xffu));
        if (!pad2)
        {

            output.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xffu));
        }

        if (!pad3)
        {

            output.push_back(static_cast<std::uint8_t>(value & 0xffu));
        }
    }

    return !output.empty();
}

bool decode_jpeg_wic(IWICImagingFactory* factory,
                     const std::vector<std::uint8_t>& jpeg,
                     DecodedFrame& frame)
{

    if (!factory || jpeg.empty() || jpeg.size() > 16u * 1024u * 1024u ||
        jpeg.size() > static_cast<size_t>(MAXDWORD))
    {

        return false;
    }

    ComPtr<IWICStream> stream;
    HRESULT result = factory->CreateStream(stream.GetAddressOf());

    if (FAILED(result))
    {

        return false;
    }

    result = stream->InitializeFromMemory(const_cast<BYTE*>(jpeg.data()),
                                         static_cast<DWORD>(jpeg.size()));
    if (FAILED(result))
    {

        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;

    result = factory->CreateDecoderFromStream(stream.Get(), nullptr,
                                               WICDecodeMetadataCacheOnLoad,
                                               decoder.GetAddressOf());
    if (FAILED(result))
    {

        return false;
    }

    ComPtr<IWICBitmapFrameDecode> source_frame;

    result = decoder->GetFrame(0, source_frame.GetAddressOf());
    
    if (FAILED(result))
    {

        return false;
    }

    ComPtr<IWICFormatConverter> converter;

    result = factory->CreateFormatConverter(converter.GetAddressOf());

    if (FAILED(result))
    {

        return false;
    }

    result = converter->Initialize(source_frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    if (FAILED(result))
    {

        return false;
    }

    UINT width = 0;
    UINT height = 0;

    result = converter->GetSize(&width, &height);

    if (FAILED(result) || width == 0 || height == 0 || width > 4096 || height > 4096)
    {

        return false;
    }

    const std::uint64_t stride64 = static_cast<std::uint64_t>(width) * 4u;
    const std::uint64_t bytes64 = stride64 * static_cast<std::uint64_t>(height);
    const std::uint64_t max_uint = static_cast<std::uint64_t>(std::numeric_limits<UINT>::max());

    if (stride64 > max_uint || bytes64 > (128ull * 1024ull * 1024ull) || bytes64 > max_uint)
    {

        return false;
    }

    DecodedFrame decoded;
    
    decoded.width = static_cast<int>(width);
    decoded.height = static_cast<int>(height);
    decoded.pixels.resize(static_cast<size_t>(bytes64));
    decoded.bgra = false;

    result = converter->CopyPixels(nullptr, static_cast<UINT>(stride64),
                                   static_cast<UINT>(bytes64), decoded.pixels.data());
    if (FAILED(result))
    {

        return false;
    }

    frame = std::move(decoded);
    return true;
}

void decode_worker_main(void)
{

    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_initialized = SUCCEEDED(com_result);

    if (FAILED(com_result))
    {
        
        app_log("browser", "WIC decode worker could not initialize COM (0x%08lx)",
                static_cast<unsigned long>(com_result));
        browser_view_set_connection_status("Windows image decoding could not initialize COM.");
        return;
    }

    ComPtr<IWICImagingFactory> factory;

    const HRESULT factory_result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                                     CLSCTX_INPROC_SERVER,
                                                     IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(factory_result))
    {

        app_log("browser", "Could not create the Windows Imaging Component factory (0x%08lx)",
                static_cast<unsigned long>(factory_result));
        browser_view_set_connection_status("Windows image decoding could not create its WIC factory.");
        
        if (com_initialized)
        {

            CoUninitialize();
        }

        return;
    }

    for (;;)
    {

        std::string encoded;
        std::chrono::steady_clock::time_point received_at{};

        {

            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [] { return g_stop || g_has_encoded_frame; });

            if (g_stop)
            {

                break;
            }

            encoded.swap(g_encoded_frame);
            received_at = g_encoded_received_at;
            g_has_encoded_frame = false;
        }

        const auto decode_started = std::chrono::steady_clock::now();

        std::vector<std::uint8_t> jpeg;
        DecodedFrame decoded;

        if (decode_base64(encoded, jpeg) && decode_jpeg_wic(factory.Get(), jpeg, decoded))
        {

            const auto decode_finished = std::chrono::steady_clock::now();
            decoded.received_at = received_at;
            g_last_decode_ms.store(std::chrono::duration<double, std::milli>(
                decode_finished - decode_started).count());
            g_decoded_frames.fetch_add(1);
            std::lock_guard<std::mutex> lock(g_mutex);

            if (!g_stop)
            {

                g_latest_decoded_frame = std::move(decoded);
                g_has_decoded_frame = true;
            }
        }
        else
        {

            bool should_log = false;

            {

                std::lock_guard<std::mutex> lock(g_mutex);

                if (!g_decode_failure_logged)
                {

                    g_decode_failure_logged = true;
                    should_log = true;
                }
            }
            if (should_log)
            {

                app_log("browser", "Chrome screencast frames could not be decoded; check WIC/JPEG support");
                browser_view_set_connection_status("Chrome is connected, but its JPEG frames could not be decoded.");
            }
        }
    }

    factory.Reset();

    if (com_initialized)
    {

        CoUninitialize();
    }
}

}

bool browser_capture_start(void* chrome_window)
{

    browser_capture_stop_stream();
    {

        std::lock_guard<std::mutex> lock(g_mutex);

        g_stop = false;
        g_has_encoded_frame = false;
        g_has_decoded_frame = false;
        g_decode_failure_logged = false;
        g_encoded_frame.clear();
        g_encoded_received_at = {};
        g_latest_decoded_frame = {};
    }

    g_last_decode_ms.store(0.0);
    g_last_upload_ms.store(0.0);
    g_last_upload_interval_ms.store(0.0);
    g_last_frame_age_ms.store(0.0);
    g_decoded_frames.store(0);
    g_uploaded_frames.store(0);
    g_previous_upload_time = {};

    if (chrome_window && browser_wgc_capture_start(chrome_window))
    {

        g_wgc_backend.store(true);
        g_stream_running.store(true);

        app_log("browser", "Browser capture backend: Windows Graphics Capture (D3D11/BGRA)");

        return true;
    }

    g_wgc_backend.store(false);

    try
    {

        g_decode_thread = std::thread(decode_worker_main);
    }
    catch (const std::exception& exception)
    {

        app_log("browser", "Could not start the Chrome JPEG decoder: %s", exception.what());

        return false;
    }

    g_stream_running.store(true);
    
    app_log("browser", "Browser capture backend: CDP JPEG/WIC fallback (quality 95)");

    return true;
}

void browser_capture_request_stop_stream(void)
{

    g_stream_running.store(false);

    if (g_wgc_backend.load())
    {

        browser_wgc_capture_request_stop();
        return;
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);

        g_stop = true;
        g_has_encoded_frame = false;
        g_encoded_frame.clear();
    }

    g_wake.notify_all();
}

void browser_capture_stop_stream(void)
{

    browser_capture_request_stop_stream();

    if (g_wgc_backend.exchange(false))
    {

        browser_wgc_capture_stop();
    }

    if (g_decode_thread.joinable())
    {

        g_decode_thread.join();
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);

        g_stop = true;
        g_has_encoded_frame = false;
        g_encoded_frame.clear();
        g_has_decoded_frame = false;
        g_latest_decoded_frame = {};
    }

    g_stream_running.store(false);
}

void browser_capture_shutdown(void)
{

    browser_capture_stop_stream();

    if (g_texture != 0)
    {

        glDeleteTextures(1, &g_texture);
        g_texture = 0;
    }

    g_texture_width = 0;
    g_texture_height = 0;
    g_previous_upload_time = {};
}

bool browser_capture_stream_is_running(void)
{

    if (!g_stream_running.load())
    {

        return false;
    }

    if (g_wgc_backend.load())
    {

        return browser_wgc_capture_is_running();
    }

    return g_decode_thread.joinable();
}

bool browser_capture_is_using_wgc(void)
{

    return g_wgc_backend.load();
}

void browser_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio)
{

    browser_wgc_capture_set_page_viewport(css_width, css_height, device_pixel_ratio);
}

void browser_capture_submit_jpeg_base64(const std::string& encoded_jpeg)
{

    if (g_wgc_backend.load() || !g_stream_running.load() || encoded_jpeg.empty() || encoded_jpeg.size() > (16u * 1024u * 1024u))
    {

        return;
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stop || !g_decode_thread.joinable())
        {
            return;
        }

        g_encoded_frame = encoded_jpeg;
        g_encoded_received_at = std::chrono::steady_clock::now();
        g_has_encoded_frame = true;
    }

    g_wake.notify_one();
}

void browser_capture_update(void)
{

    DecodedFrame frame;

    if (g_wgc_backend.load())
    {

        BrowserWgcFrame wgc_frame;

        if (!browser_wgc_capture_take_latest(&wgc_frame))
        {

            return;
        }

        frame.width = wgc_frame.width;
        frame.height = wgc_frame.height;
        frame.bgra = true;

        frame.received_at = wgc_frame.captured_at;
        frame.pixels = std::move(wgc_frame.bgra);
        g_last_decode_ms.store(wgc_frame.copy_ms);
        g_decoded_frames.fetch_add(1);
    }
    else
    {

        {

            std::lock_guard<std::mutex> lock(g_mutex);

            if (!g_has_decoded_frame)
            {

                return;
            }

            frame = std::move(g_latest_decoded_frame);

            g_latest_decoded_frame = {};
            g_has_decoded_frame = false;
        }
    }

    const std::uint64_t expected_bytes = static_cast<std::uint64_t>(std::max(0, frame.width)) *
                                         static_cast<std::uint64_t>(std::max(0, frame.height)) * 4ull;
    if (frame.width <= 0 || frame.height <= 0 || expected_bytes == 0 ||
        expected_bytes > (256ull * 1024ull * 1024ull) || frame.pixels.size() != expected_bytes)
    {

        return;
    }

    const auto upload_started = std::chrono::steady_clock::now();
    const auto upload_now = upload_started;

    if (frame.received_at.time_since_epoch().count() != 0)
    {

        g_last_frame_age_ms.store(std::chrono::duration<double, std::milli>(
            upload_now - frame.received_at).count());
    }
    if (g_previous_upload_time.time_since_epoch().count() != 0)
    {

        g_last_upload_interval_ms.store(std::chrono::duration<double, std::milli>(
            upload_now - g_previous_upload_time).count());
    }

    g_previous_upload_time = upload_now;

    GLint previous_texture = 0;
    GLint previous_unpack_alignment = 4;

    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment);

    if (g_texture == 0)
    {

        glGenTextures(1, &g_texture);
        glBindTexture(GL_TEXTURE_2D, g_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    else
    {

        glBindTexture(GL_TEXTURE_2D, g_texture);
    }

    const GLenum pixel_format = frame.bgra ? GL_BGRA : GL_RGBA;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    if (g_texture_width != frame.width || g_texture_height != frame.height)
    {

        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, frame.width, frame.height, 0,
                     pixel_format, GL_UNSIGNED_BYTE, frame.pixels.data());
        g_texture_width = frame.width;
        g_texture_height = frame.height;
    }
    else
    {

        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame.width, frame.height,
                        pixel_format, GL_UNSIGNED_BYTE, frame.pixels.data());
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));

    const auto upload_finished = std::chrono::steady_clock::now();
    g_last_upload_ms.store(std::chrono::duration<double, std::milli>(
        upload_finished - upload_started).count());
    g_uploaded_frames.fetch_add(1);
}

unsigned int browser_capture_texture(int* width, int* height)
{

    if (width)
    {

        *width = g_texture_width;
    }

    if (height)
    {

        *height = g_texture_height;
    }

    return static_cast<unsigned int>(g_texture);
}

void browser_capture_get_diagnostics(BrowserCaptureDiagnostics* diagnostics)
{

    if (!diagnostics)
    {

        return;
    }

    diagnostics->texture_width = g_texture_width;
    diagnostics->texture_height = g_texture_height;
    diagnostics->decode_ms = g_last_decode_ms.load();
    diagnostics->upload_ms = g_last_upload_ms.load();
    diagnostics->upload_interval_ms = g_last_upload_interval_ms.load();
    diagnostics->frame_age_ms = g_last_frame_age_ms.load();
    diagnostics->decoded_frames = g_decoded_frames.load();
    diagnostics->uploaded_frames = g_uploaded_frames.load();
    diagnostics->using_wgc = g_wgc_backend.load();
}
