/*
 * Tri_Player - Windows Graphics Capture backend for the browser.
 *
 * Captures the Chrome window through Windows Graphics Capture, crops the
 * captured window to the actual webpage viewport, and makes the newest BGRA
 * frame available to the browser capture pipeline.
 *
 * Notes:
 * - This is the Windows-native capture path; browser_capture.cpp handles the
 *   fallback path and OpenGL texture upload.
 * - Frame acquisition and graphics-resource ownership must remain thread-safe.
 */
#include "browser/browser_wgc_capture.h"

#include "core/log.h"

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace
{

    using Microsoft::WRL::ComPtr;
    using winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;
    using winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
    using winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
    using winrt::Windows::Graphics::Capture::GraphicsCaptureSession;
    using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
    using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;

    constexpr std::size_t kMaximumFrameBytes = 256u * 1024u * 1024u;
    constexpr int kMaximumFrameDimension = 8192;

    class WinrtApartmentScope
    {

    public:
        WinrtApartmentScope()
        {

            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized_ = true;
        }
        ~WinrtApartmentScope()
        {

            if (initialized_)
            {

                winrt::uninit_apartment();
            }
        }

        WinrtApartmentScope(const WinrtApartmentScope&) = delete;
        WinrtApartmentScope& operator=(const WinrtApartmentScope&) = delete;

    private:
        bool initialized_ = false;
    };

    std::mutex g_mutex;
    std::condition_variable g_wake;
    std::condition_variable g_start_wake;
    std::thread g_worker;
    std::atomic<bool> g_stop{false};
    std::atomic<bool> g_running{false};
    std::atomic<bool> g_frame_pending{false};

    bool g_start_finished = false;
    bool g_start_succeeded = false;

    std::string g_error;
    BrowserWgcFrame g_latest_frame;

    bool g_has_latest_frame = false;

    std::atomic<int> g_viewport_width{0};
    std::atomic<int> g_viewport_height{0};
    std::atomic<double> g_viewport_dpr{1.0};

    void set_start_result(bool succeeded, const std::string& error)
    {

        {

            std::lock_guard<std::mutex> lock(g_mutex);

            if (g_start_finished)
            {

                return;
            }

            g_start_finished = true;
            g_start_succeeded = succeeded;

            if (!error.empty())
            {

                g_error = error;
            }
        }

        g_start_wake.notify_all();
    }

    std::string hresult_text(const char* operation, HRESULT result)
    {

        char text[192]{};

        std::snprintf(text, sizeof(text), "%s failed (HRESULT 0x%08lX)", operation,
                    static_cast<unsigned long>(result));
        return text;
    }

    bool create_d3d_device(ComPtr<ID3D11Device>& device,
                        ComPtr<ID3D11DeviceContext>& context,
                        std::string& error)
    {

        constexpr D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };

        HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                        levels, static_cast<UINT>(std::size(levels)),
                                        D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(),
                                        nullptr, context.ReleaseAndGetAddressOf());
        if (result == E_INVALIDARG)
        {

            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels + 1, static_cast<UINT>(std::size(levels) - 1),
                                    D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(),
                                    nullptr, context.ReleaseAndGetAddressOf());
        }
        if (FAILED(result))
        {

            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels + 1, static_cast<UINT>(std::size(levels) - 1),
                                    D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(),
                                    nullptr, context.ReleaseAndGetAddressOf());
        }

        if (FAILED(result))
        {

            error = hresult_text("D3D11CreateDevice", result);
            return false;
        }
        return true;
    }

    bool create_capture_item(HWND window, GraphicsCaptureItem& item, std::string& error)
    {

        if (!window || !IsWindow(window))
        {
            
            error = "Chrome's native window handle is unavailable for WGC capture.";
            return false;
        }

        try
        {

            auto activation_factory = winrt::get_activation_factory<GraphicsCaptureItem>();
            auto interop_factory = activation_factory.as<IGraphicsCaptureItemInterop>();

            winrt::check_hresult(interop_factory->CreateForWindow(
                window,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item)));

            return static_cast<bool>(item);
        }
        catch (const winrt::hresult_error& exception)
        {

            error = "Could not create a Windows Graphics Capture item: " +
                    winrt::to_string(exception.message());
            return false;
        }
    }

    struct CropRect
    {

        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        int client_left_px = 0;
        int client_top_px = 0;
        int client_width_px = 0;
        int client_height_px = 0;
        int requested_width = 0;
        int requested_height = 0;
    };

    CropRect calculate_page_crop(HWND window, int frame_width, int frame_height)
    {

        CropRect crop{};

        if (frame_width <= 0 || frame_height <= 0)
        {

            return crop;
        }

        const int css_width = g_viewport_width.load();
        const int css_height = g_viewport_height.load();
        const double dpr = g_viewport_dpr.load();

        if (css_width <= 0 || css_height <= 0 || !std::isfinite(dpr) || dpr <= 0.1 || dpr > 8.0)
        {

            return crop;
        }

        RECT window_rect{};
        RECT client_rect{};
        POINT client_origin{0, 0};

        const bool have_geometry = window && IsWindow(window) &&
            GetWindowRect(window, &window_rect) && GetClientRect(window, &client_rect) &&
            ClientToScreen(window, &client_origin);

        int client_width_px = frame_width;
        int client_height_px = frame_height;
        int client_left_px = 0;
        int client_top_px = 0;

        if (have_geometry)
        {

            const int outer_width = std::max(1L, window_rect.right - window_rect.left);
            const int outer_height = std::max(1L, window_rect.bottom - window_rect.top);
            const int client_width = std::max(1L, client_rect.right - client_rect.left);
            const int client_height = std::max(1L, client_rect.bottom - client_rect.top);
            const bool client_only = std::abs(frame_width - client_width) <= 3 &&
                                    std::abs(frame_height - client_height) <= 3;
            if (client_only)
            {

                client_width_px = frame_width;
                client_height_px = frame_height;
            }
            else
            {

                const double scale_x = static_cast<double>(frame_width) / outer_width;
                const double scale_y = static_cast<double>(frame_height) / outer_height;

                client_left_px = static_cast<int>(std::lround((client_origin.x - window_rect.left) * scale_x));
                client_top_px = static_cast<int>(std::lround((client_origin.y - window_rect.top) * scale_y));
                client_width_px = static_cast<int>(std::lround(client_width * scale_x));
                client_height_px = static_cast<int>(std::lround(client_height * scale_y));
            }
        }

        const int requested_width = static_cast<int>(std::lround(css_width * dpr));
        const int requested_height = static_cast<int>(std::lround(css_height * dpr));
        crop.client_left_px = client_left_px;
        crop.client_top_px = client_top_px;
        crop.client_width_px = client_width_px;
        crop.client_height_px = client_height_px;
        crop.requested_width = requested_width;
        crop.requested_height = requested_height;

        if (requested_width <= 0 || requested_height <= 0)
        {

            return crop;
        }

        crop.width = std::clamp(requested_width, 1, std::min(client_width_px, frame_width));
        crop.height = std::clamp(requested_height, 1, std::min(client_height_px, frame_height));
        crop.x = client_left_px + std::max(0, (client_width_px - crop.width) / 2);
        crop.y = client_top_px + std::max(0, client_height_px - crop.height);
        crop.x = std::clamp(crop.x, 0, std::max(0, frame_width - crop.width));
        crop.y = std::clamp(crop.y, 0, std::max(0, frame_height - crop.height));

        if (crop.width <= 0 || crop.height <= 0 || crop.x + crop.width > frame_width ||
            crop.y + crop.height > frame_height)
        {

            return {};
        }

        return crop;
    }

    bool copy_capture_frame(ID3D11Device* device,
                            ID3D11DeviceContext* context,
                            const Direct3D11CaptureFrame& frame,
                            HWND window,
                            ComPtr<ID3D11Texture2D>& staging,
                            BrowserWgcFrame& output,
                            std::string& error)
    {

        try
        {

            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> source;
            const HRESULT interface_result = access->GetInterface(
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(source.GetAddressOf()));
            if (FAILED(interface_result) || !source)
            {

                error = hresult_text("GetInterface(ID3D11Texture2D)", interface_result);
                return false;
            }

            D3D11_TEXTURE2D_DESC source_desc{};
            source->GetDesc(&source_desc);

            if (source_desc.Width == 0 || source_desc.Height == 0 ||
                source_desc.Width > kMaximumFrameDimension || source_desc.Height > kMaximumFrameDimension ||
                source_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || source_desc.SampleDesc.Count != 1)
            {

                error = "WGC supplied an unsupported frame texture format or size.";
                return false;
            }

            if (!staging)
            {

                D3D11_TEXTURE2D_DESC staging_desc = source_desc;
                staging_desc.Usage = D3D11_USAGE_STAGING;
                staging_desc.BindFlags = 0;
                staging_desc.MiscFlags = 0;
                staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

                const HRESULT create_result = device->CreateTexture2D(
                    &staging_desc, nullptr, staging.GetAddressOf());
                if (FAILED(create_result))
                {

                    error = hresult_text("CreateTexture2D(staging)", create_result);
                    return false;
                }
            }

            context->CopyResource(staging.Get(), source.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT map_result = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);

            if (FAILED(map_result))
            {

                error = hresult_text("Map(WGC staging texture)", map_result);
                return false;
            }

            const CropRect crop = calculate_page_crop(window,
                static_cast<int>(source_desc.Width), static_cast<int>(source_desc.Height));
            const bool crop_is_offset = crop.x != crop.client_left_px || crop.y != crop.client_top_px;
            const bool crop_is_smaller_than_viewport =
                crop.width != crop.requested_width || crop.height != crop.requested_height;
            if (crop_is_offset || crop_is_smaller_than_viewport)
            {

                static int last_frame_width = -1;
                static int last_frame_height = -1;
                static int last_client_left = -1;
                static int last_client_top = -1;
                static int last_client_width = -1;
                static int last_client_height = -1;
                static int last_requested_width = -1;
                static int last_requested_height = -1;
                static int last_crop_x = -1;
                static int last_crop_y = -1;
                static int last_crop_width = -1;
                static int last_crop_height = -1;

                if (last_frame_width != static_cast<int>(source_desc.Width) ||
                    last_frame_height != static_cast<int>(source_desc.Height) ||
                    last_client_left != crop.client_left_px ||
                    last_client_top != crop.client_top_px ||
                    last_client_width != crop.client_width_px ||
                    last_client_height != crop.client_height_px ||
                    last_requested_width != crop.requested_width ||
                    last_requested_height != crop.requested_height ||
                    last_crop_x != crop.x || last_crop_y != crop.y ||
                    last_crop_width != crop.width || last_crop_height != crop.height)
                {

                    app_log("browser", "WGC page crop: frame=%dx%d client=(%d,%d)+%dx%d requested=%dx%d crop=(%d,%d)+%dx%d",
                            static_cast<int>(source_desc.Width), static_cast<int>(source_desc.Height),
                            crop.client_left_px, crop.client_top_px,
                            crop.client_width_px, crop.client_height_px,
                            crop.requested_width, crop.requested_height,
                            crop.x, crop.y, crop.width, crop.height);
                    last_frame_width = static_cast<int>(source_desc.Width);
                    last_frame_height = static_cast<int>(source_desc.Height);
                    last_client_left = crop.client_left_px;
                    last_client_top = crop.client_top_px;
                    last_client_width = crop.client_width_px;
                    last_client_height = crop.client_height_px;
                    last_requested_width = crop.requested_width;
                    last_requested_height = crop.requested_height;
                    last_crop_x = crop.x;
                    last_crop_y = crop.y;
                    last_crop_width = crop.width;
                    last_crop_height = crop.height;
                }
            }
            const std::uint64_t row_bytes = static_cast<std::uint64_t>(crop.width) * 4u;
            const std::uint64_t frame_bytes = row_bytes * static_cast<std::uint64_t>(crop.height);

            if (crop.width <= 0 || crop.height <= 0 || row_bytes > mapped.RowPitch ||
                frame_bytes == 0 || frame_bytes > kMaximumFrameBytes)
            {

                context->Unmap(staging.Get(), 0);
                error = "WGC page crop is not ready or exceeds the frame-size limit.";

                return false;
            }

            BrowserWgcFrame next;
            
            next.width = crop.width;
            next.height = crop.height;
            next.bgra.resize(static_cast<std::size_t>(frame_bytes));

            const auto* source_bytes = static_cast<const std::uint8_t*>(mapped.pData);

            for (int row = 0; row < crop.height; ++row)
            {

                const std::uint8_t* source_row = source_bytes +
                    static_cast<std::size_t>(crop.y + row) * mapped.RowPitch +
                    static_cast<std::size_t>(crop.x) * 4u;
                std::uint8_t* destination_row = next.bgra.data() +
                    static_cast<std::size_t>(row) * static_cast<std::size_t>(row_bytes);
                std::memcpy(destination_row, source_row, static_cast<std::size_t>(row_bytes));
            }
            context->Unmap(staging.Get(), 0);

            output = std::move(next);

            return true;
        }
        catch (const winrt::hresult_error& exception)
        {

            error = "WGC frame surface access failed: " + winrt::to_string(exception.message());
            return false;
        }
    }

    void capture_worker_main(HWND window)
    {

        try
        {

            WinrtApartmentScope apartment;

            if (!GraphicsCaptureSession::IsSupported())
            {

                set_start_result(false, "Windows Graphics Capture is not supported on this system.");
                return;
            }

            GraphicsCaptureItem item{nullptr};
            std::string error;

            if (!create_capture_item(window, item, error))
            {

                set_start_result(false, error);
                return;
            }

            ComPtr<ID3D11Device> d3d_device;
            ComPtr<ID3D11DeviceContext> d3d_context;

            if (!create_d3d_device(d3d_device, d3d_context, error))
            {

                set_start_result(false, error);
                return;
            }

            ComPtr<ID3D11Multithread> multithread_context;

            if (SUCCEEDED(d3d_context.As(&multithread_context)) && multithread_context)
            {

                multithread_context->SetMultithreadProtected(TRUE);
            }

            ComPtr<IDXGIDevice> dxgi_device;
            HRESULT result = d3d_device.As(&dxgi_device);

            if (FAILED(result))
            {

                set_start_result(false, hresult_text("QueryInterface(IDXGIDevice)", result));
                return;
            }

            winrt::com_ptr<::IInspectable> inspectable_device;
            result = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable_device.put());

            if (FAILED(result))
            {

                set_start_result(false, hresult_text("CreateDirect3D11DeviceFromDXGIDevice", result));
                return;
            }

            const IDirect3DDevice capture_device = inspectable_device.as<IDirect3DDevice>();

            auto capture_size = item.Size();

            if (capture_size.Width <= 0 || capture_size.Height <= 0)
            {

                set_start_result(false, "Chrome's capture window has an invalid size.");
                return;
            }

            auto frame_pool = Direct3D11CaptureFramePool::CreateFreeThreaded(
                capture_device, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, capture_size);
            auto session = frame_pool.CreateCaptureSession(item);

            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled"))
            {

                session.IsCursorCaptureEnabled(false);
            }

            const auto frame_token = frame_pool.FrameArrived(
                [](const Direct3D11CaptureFramePool&, const winrt::Windows::Foundation::IInspectable&)
                {
                    g_frame_pending.store(true);
                    g_wake.notify_one();
                });
            const auto closed_token = item.Closed(
                [](const GraphicsCaptureItem&, const winrt::Windows::Foundation::IInspectable&)
                {
                    g_stop.store(true);
                    g_wake.notify_all();
                });

            session.StartCapture();
            g_running.store(true);

            set_start_result(true, {});

            app_log("browser", "Windows Graphics Capture started for Chrome HWND %p (%d x %d)",
                    window, capture_size.Width, capture_size.Height);

            ComPtr<ID3D11Texture2D> staging;

            while (!g_stop.load())
            {

                {

                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_wake.wait_for(lock, std::chrono::milliseconds(250), []
                    {

                        return g_stop.load() || g_frame_pending.load();
                    });
                    g_frame_pending.store(false);
                }

                if (g_stop.load())
                {

                    break;
                }

                for (;;)
                {

                    Direct3D11CaptureFrame frame = frame_pool.TryGetNextFrame();

                    if (!frame)
                    {

                        break;
                    }

                    const auto new_size = frame.ContentSize();

                    if (new_size.Width > 0 && new_size.Height > 0 &&
                        (new_size.Width != capture_size.Width || new_size.Height != capture_size.Height))
                    {

                        frame.Close();
                        capture_size = new_size;
                        
                        frame_pool.Recreate(capture_device,
                            DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, capture_size);
                        staging.Reset();
                        app_log("browser", "WGC capture surface resized to %d x %d",
                                capture_size.Width, capture_size.Height);
                        break;
                    }

                    BrowserWgcFrame captured;
                    
                    std::string frame_error;
                    
                    const bool copied = copy_capture_frame(d3d_device.Get(), d3d_context.Get(),
                        frame, window, staging, captured, frame_error);
                    frame.Close();
                    if (!copied)
                    {

                        if (frame_error.find("crop is not ready") == std::string::npos)
                        {

                            app_log("browser", "WGC frame skipped: %s", frame_error.c_str());
                        }

                        continue;
                    }

                    {

                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_latest_frame = std::move(captured);
                        g_has_latest_frame = true;
                    }
                }
            }

            frame_pool.FrameArrived(frame_token);
            item.Closed(closed_token);
            session.Close();
            frame_pool.Close();
        }
        catch (const winrt::hresult_error& exception)
        {

            const std::string message = "Windows Graphics Capture failed: " +
                                        winrt::to_string(exception.message());
            app_log("browser", "%s", message.c_str());
            
            set_start_result(false, message);
        }
        catch (const std::exception& exception)
        {

            const std::string message = std::string("Windows Graphics Capture failed: ") + exception.what();
            app_log("browser", "%s", message.c_str());
            
            set_start_result(false, message);
        }
        catch (...)
        {

            set_start_result(false, "Windows Graphics Capture failed with an unknown error.");
            
            app_log("browser", "Windows Graphics Capture failed with an unknown error");
        }

        g_running.store(false);

        {

            std::lock_guard<std::mutex> lock(g_mutex);
            g_has_latest_frame = false;

            if (g_error.empty() && g_stop.load())
            {

                g_error = "";
            }
        }
    }

}

bool browser_wgc_capture_start(void* chrome_window)
{

    browser_wgc_capture_stop();

    if (!chrome_window)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_error = "Chrome's native window handle is unavailable.";
        return false;
    }

    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_start_finished = false;
        g_start_succeeded = false;
        g_error.clear();
        g_has_latest_frame = false;
        g_latest_frame = {};
    }

    g_stop.store(false);
    g_running.store(false);
    g_frame_pending.store(false);

    try
    {

        g_worker = std::thread(capture_worker_main, static_cast<HWND>(chrome_window));
    }
    catch (const std::exception& exception)
    {

        std::lock_guard<std::mutex> lock(g_mutex);
        g_error = std::string("Could not start the WGC worker: ") + exception.what();

        return false;
    }

    std::unique_lock<std::mutex> lock(g_mutex);

    const bool completed = g_start_wake.wait_for(lock, std::chrono::seconds(3), []
    {

        return g_start_finished;
    });
    const bool succeeded = completed && g_start_succeeded;
    const std::string error = g_error;
    
    lock.unlock();

    if (!succeeded)
    {

        browser_wgc_capture_request_stop();

        if (g_worker.joinable())
        {

            g_worker.join();
        }
        {

            std::lock_guard<std::mutex> state_lock(g_mutex);
            g_error = completed ? error : "Timed out while starting Windows Graphics Capture.";
        }

        app_log("browser", "WGC unavailable; falling back to the CDP JPEG capture path: %s",
                browser_wgc_capture_last_error());
        return false;
    }
    return true;
}

void browser_wgc_capture_request_stop(void)
{

    g_stop.store(true);
    g_wake.notify_all();
}

void browser_wgc_capture_stop(void)
{

    browser_wgc_capture_request_stop();

    if (g_worker.joinable())
    {

        g_worker.join();
    }

    g_running.store(false);
}

bool browser_wgc_capture_is_running(void)
{

    return g_running.load() && !g_stop.load();
}

void browser_wgc_capture_set_page_viewport(int css_width, int css_height, double device_pixel_ratio)
{

    if (css_width < 0 || css_height < 0 || !std::isfinite(device_pixel_ratio) ||
        device_pixel_ratio <= 0.1 || device_pixel_ratio > 8.0)
    {

        return;
    }

    g_viewport_width.store(css_width);
    g_viewport_height.store(css_height);
    g_viewport_dpr.store(device_pixel_ratio);
    g_wake.notify_one();
}

bool browser_wgc_capture_take_latest(BrowserWgcFrame* frame)
{

    if (!frame)
    {

        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    if (!g_has_latest_frame)
    {

        return false;
    }

    *frame = std::move(g_latest_frame);

    g_latest_frame = {};
    g_has_latest_frame = false;

    return true;
}

const char* browser_wgc_capture_last_error(void)
{

    return g_error.c_str();
}

#else

bool browser_wgc_capture_start(void*) { return false; }
void browser_wgc_capture_request_stop(void) {}
void browser_wgc_capture_stop(void) {}
bool browser_wgc_capture_is_running(void) { return false; }
void browser_wgc_capture_set_page_viewport(int, int, double) {}
bool browser_wgc_capture_take_latest(BrowserWgcFrame*) { return false; }

const char* browser_wgc_capture_last_error(void) { return "WGC is only available on Windows."; }

#endif
