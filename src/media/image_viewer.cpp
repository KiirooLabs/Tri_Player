/*
 * media/image_viewer.cpp - WIC still-image decoding and independent GL texture lifecycle.
 *
 * WIC decodes the selected file to RGBA pixels. This module uploads those pixels to
 * an OpenGL texture without creating, opening, pausing, or otherwise controlling mpv.
 */
#include "image_viewer.h"
#include "ai/depth_inference.h"
#include "manga_scene_renderer.h"
#include "core/log.h"

#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <GL/gl.h>

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_MAX_TEXTURE_SIZE
#define GL_MAX_TEXTURE_SIZE 0x0D33
#endif

#include <cstdint>
#include <limits>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace
{

    ImageViewerState g_state;

    bool decode_image(const std::filesystem::path& path,
                      UINT& width,
                      UINT& height,
                      std::vector<BYTE>& pixels)
    {

        const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool uninitialize_com = com_result == S_OK || com_result == S_FALSE;
        if (FAILED(com_result) && com_result != RPC_E_CHANGED_MODE)
        {

            app_log("image", "COM initialization failed: 0x%08lX",
                    static_cast<unsigned long>(com_result));
            return false;
        }

        bool success = false;
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;

        HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                          CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&factory));
        if (SUCCEEDED(result))
        {

            result = factory->CreateDecoderFromFilename(
                path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
        }

        if (SUCCEEDED(result))
        {

            result = decoder->GetFrame(0, &frame);
        }

        if (SUCCEEDED(result))
        {

            result = frame->GetSize(&width, &height);
        }

        if (SUCCEEDED(result) && width > 0 && height > 0 &&
            width <= static_cast<UINT>(std::numeric_limits<GLsizei>::max()) &&
            height <= static_cast<UINT>(std::numeric_limits<GLsizei>::max()) &&
            width <= std::numeric_limits<UINT>::max() / 4 &&
            static_cast<uint64_t>(width) * static_cast<uint64_t>(height) <=
                static_cast<uint64_t>(std::numeric_limits<UINT>::max() / 4) &&
            static_cast<uint64_t>(width) * static_cast<uint64_t>(height) <=
                static_cast<uint64_t>(std::numeric_limits<size_t>::max() / 4))
        {

            result = factory->CreateFormatConverter(&converter);
        }
        else if (SUCCEEDED(result))
        {

            result = E_INVALIDARG;
        }

        if (SUCCEEDED(result))
        {

            result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                           WICBitmapDitherTypeNone, nullptr, 0.0,
                                           WICBitmapPaletteTypeCustom);
        }

        if (SUCCEEDED(result))
        {

            const UINT stride = width * 4;
            pixels.resize(static_cast<size_t>(stride) * height);
            result = converter->CopyPixels(nullptr, stride,
                                           static_cast<UINT>(pixels.size()), pixels.data());
        }

        if (SUCCEEDED(result))
        {

            success = true;
        }
        else
        {

            app_log("image", "WIC could not decode '%ls': 0x%08lX",
                    path.c_str(), static_cast<unsigned long>(result));
        }

        if (uninitialize_com)
        {

            CoUninitialize();
        }

        return success;
    }

}

bool image_viewer_open(const std::filesystem::path& path)
{

    if (path.empty())
    {

        return false;
    }

    UINT width = 0;
    UINT height = 0;
    std::vector<BYTE> pixels;
    if (!decode_image(path, width, height, pixels))
    {

        return false;
    }

    GLint maximum_texture_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum_texture_size);
    if (maximum_texture_size > 0 &&
        (width > static_cast<UINT>(maximum_texture_size) ||
         height > static_cast<UINT>(maximum_texture_size)))
    {

        app_log("image", "Image dimensions exceed the GPU texture limit: %ux%u",
                width, height);
        return false;
    }

    while (glGetError() != GL_NO_ERROR)
    {
    }

    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (texture == 0)
    {

        app_log("image", "Could not allocate an OpenGL texture for '%ls'", path.c_str());
        return false;
    }

    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLint previous_unpack_alignment = 4;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));

    if (glGetError() != GL_NO_ERROR)
    {

        glDeleteTextures(1, &texture);
        app_log("image", "OpenGL texture upload failed for '%ls'", path.c_str());
        return false;
    }

    manga_scene_renderer_close();
    if (g_state.texture != 0)
    {

        glDeleteTextures(1, &g_state.texture);
    }

    g_state.loaded = true;
    g_state.width = static_cast<int>(width);
    g_state.height = static_cast<int>(height);
    g_state.texture = texture;
    g_state.path = path;

    const std::wstring image_stem = path.stem().wstring();
    const bool is_depth_output = _wcsicmp(path.extension().c_str(), L".png") == 0 &&
        image_stem.size() >= 6 &&
        _wcsicmp(image_stem.c_str() + image_stem.size() - 6, L"_depth") == 0;
    if (is_depth_output)
    {

        app_log("depth-inference", "Opened a generated depth map as a regular image; master Depth setting remains unchanged");
    }
    else if (depth_inference_is_enabled())
    {

        if (!depth_inference_request(path, width, height))
        {

            app_log("depth-inference", "Could not queue automatic inference for local image '%ls'",
                    path.c_str());
        }
    }

    app_log("image", "Opened image independently: %ls (%ux%u)",
            path.c_str(), width, height);
    return true;
}

void image_viewer_close(void)
{

    manga_scene_renderer_close();
    if (g_state.texture != 0)
    {

        glDeleteTextures(1, &g_state.texture);
    }

    g_state = {};
}

void image_viewer_shutdown(void)
{

    image_viewer_close();
}

const ImageViewerState& image_viewer_get_state(void)
{

    return g_state;
}
