/*
 * media/manga_scene_renderer.cpp - Depth-separated manga layers for OpenXR.
 *
 * The source page is divided into alpha-masked planes using the 16-bit depth
 * image produced by the external Depth Anything V2 worker. Each plane is
 * positioned at a different distance from a shared world-space anchor.
 */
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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER 0x8B31
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER 0x8B30
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS 0x8B81
#endif
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS 0x8B82
#endif
#ifndef GL_INFO_LOG_LENGTH
#define GL_INFO_LOG_LENGTH 0x8B84
#endif
#ifndef GL_CURRENT_PROGRAM
#define GL_CURRENT_PROGRAM 0x8B8D
#endif
#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#endif
#ifndef GL_ACTIVE_TEXTURE
#define GL_ACTIVE_TEXTURE 0x84E0
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_MAX_TEXTURE_SIZE
#define GL_MAX_TEXTURE_SIZE 0x0D33
#endif
#ifndef GL_BLEND_SRC_RGB
#define GL_BLEND_SRC_RGB 0x80C9
#endif
#ifndef GL_BLEND_DST_RGB
#define GL_BLEND_DST_RGB 0x80C8
#endif
#ifndef GL_BLEND_SRC_ALPHA
#define GL_BLEND_SRC_ALPHA 0x80CB
#endif
#ifndef GL_BLEND_DST_ALPHA
#define GL_BLEND_DST_ALPHA 0x80CA
#endif

namespace
{

    constexpr int kLayerCount = 6;
    constexpr float kBaseDistanceMeters = 2.40f;
    constexpr float kBaseHeightMeters = 2.40f;
    constexpr float kMinimumDepthStrengthMeters = 0.0f;
    constexpr float kMaximumDepthStrengthMeters = 0.30f;
    constexpr float kDefaultDepthStrengthMeters = 0.30f;
    constexpr int kLayerMaskOverlapPixels = 2;
    constexpr std::size_t kMaximumScenePixels = 8U * 1024U * 1024U;

    struct GlFunctions
    {

        using CreateShader = GLuint(APIENTRY*)(GLenum);
        using ShaderSource = void(APIENTRY*)(GLuint, GLsizei, const char* const*, const GLint*);
        using CompileShader = void(APIENTRY*)(GLuint);
        using GetShaderiv = void(APIENTRY*)(GLuint, GLenum, GLint*);
        using GetShaderInfoLog = void(APIENTRY*)(GLuint, GLsizei, GLsizei*, char*);
        using DeleteShader = void(APIENTRY*)(GLuint);
        using CreateProgram = GLuint(APIENTRY*)(void);
        using AttachShader = void(APIENTRY*)(GLuint, GLuint);
        using LinkProgram = void(APIENTRY*)(GLuint);
        using GetProgramiv = void(APIENTRY*)(GLuint, GLenum, GLint*);
        using GetProgramInfoLog = void(APIENTRY*)(GLuint, GLsizei, GLsizei*, char*);
        using DeleteProgram = void(APIENTRY*)(GLuint);
        using UseProgram = void(APIENTRY*)(GLuint);
        using GetUniformLocation = GLint(APIENTRY*)(GLuint, const char*);
        using Uniform1i = void(APIENTRY*)(GLint, GLint);
        using Uniform1f = void(APIENTRY*)(GLint, GLfloat);
        using Uniform2f = void(APIENTRY*)(GLint, GLfloat, GLfloat);
        using Uniform3f = void(APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat);
        using Uniform4f = void(APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
        using GenVertexArrays = void(APIENTRY*)(GLsizei, GLuint*);
        using BindVertexArray = void(APIENTRY*)(GLuint);
        using DeleteVertexArrays = void(APIENTRY*)(GLsizei, const GLuint*);
        using ActiveTexture = void(APIENTRY*)(GLenum);
        using BlendFuncSeparate = void(APIENTRY*)(GLenum, GLenum, GLenum, GLenum);

        CreateShader create_shader = nullptr;
        ShaderSource shader_source = nullptr;
        CompileShader compile_shader = nullptr;
        GetShaderiv get_shader_iv = nullptr;
        GetShaderInfoLog get_shader_info_log = nullptr;
        DeleteShader delete_shader = nullptr;
        CreateProgram create_program = nullptr;
        AttachShader attach_shader = nullptr;
        LinkProgram link_program = nullptr;
        GetProgramiv get_program_iv = nullptr;
        GetProgramInfoLog get_program_info_log = nullptr;
        DeleteProgram delete_program = nullptr;
        UseProgram use_program = nullptr;
        GetUniformLocation get_uniform_location = nullptr;
        Uniform1i uniform_1i = nullptr;
        Uniform1f uniform_1f = nullptr;
        Uniform2f uniform_2f = nullptr;
        Uniform3f uniform_3f = nullptr;
        Uniform4f uniform_4f = nullptr;
        GenVertexArrays gen_vertex_arrays = nullptr;
        BindVertexArray bind_vertex_array = nullptr;
        DeleteVertexArrays delete_vertex_arrays = nullptr;
        ActiveTexture active_texture = nullptr;
        BlendFuncSeparate blend_func_separate = nullptr;
    };

    struct SceneUniforms
    {

        GLint layer = -1;
        GLint eye_position = -1;
        GLint eye_orientation = -1;
        GLint anchor_position = -1;
        GLint anchor_orientation = -1;
        GLint frustum = -1;
        GLint plane_size = -1;
        GLint layer_distance = -1;
    };

    struct MangaSceneState
    {

        bool loaded = false;
        bool enabled = false;
        int width = 0;
        int height = 0;
        float depth_strength = kDefaultDepthStrengthMeters;
        std::filesystem::path source_path;
        std::filesystem::path depth_path;
        std::array<GLuint, kLayerCount> layer_textures = {};
    };

    GlFunctions g_gl;
    SceneUniforms g_uniforms;
    MangaSceneState g_scene;
    GLuint g_program = 0;
    GLuint g_vertex_array = 0;
    bool g_renderer_initialized = false;
    bool g_renderer_failed = false;
    std::string g_renderer_error;

    const char* kVertexShader = R"GLSL(#version 130
    uniform vec3 u_eye_position;
    uniform vec4 u_eye_orientation;
    uniform vec3 u_anchor_position;
    uniform vec4 u_anchor_orientation;
    uniform vec4 u_frustum;
    uniform vec2 u_plane_size;
    uniform float u_layer_distance;
    out vec2 v_uv;

    vec3 quat_rotate(vec4 q, vec3 v)
    {
        return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
    }

    void main()
    {
        vec2 uv;
        if (gl_VertexID == 0) uv = vec2(0.0, 0.0);
        else if (gl_VertexID == 1) uv = vec2(1.0, 0.0);
        else if (gl_VertexID == 2) uv = vec2(1.0, 1.0);
        else if (gl_VertexID == 3) uv = vec2(0.0, 0.0);
        else if (gl_VertexID == 4) uv = vec2(1.0, 1.0);
        else uv = vec2(0.0, 1.0);

        vec2 local_xy = vec2((uv.x - 0.5) * u_plane_size.x,
                             (0.5 - uv.y) * u_plane_size.y);
        vec3 local_position = vec3(local_xy, -u_layer_distance);
        vec3 world_position = u_anchor_position +
                              quat_rotate(u_anchor_orientation, local_position);
        vec4 inverse_eye = vec4(-u_eye_orientation.xyz, u_eye_orientation.w);
        vec3 view_position = quat_rotate(inverse_eye, world_position - u_eye_position);
        float view_depth = max(-view_position.z, 0.0001);
        vec2 ray_slope = view_position.xy / view_depth;
        vec2 frustum_center = vec2((u_frustum.x + u_frustum.y) * 0.5,
                                   (u_frustum.z + u_frustum.w) * 0.5);
        vec2 frustum_half = vec2((u_frustum.y - u_frustum.x) * 0.5,
                                 (u_frustum.w - u_frustum.z) * 0.5);
        vec2 ndc = (ray_slope - frustum_center) / max(frustum_half, vec2(0.0001));
        gl_Position = vec4(ndc * view_depth, 0.0, view_depth);
        v_uv = uv;
    }
    )GLSL";

    const char* kFragmentShader = R"GLSL(#version 130
    uniform sampler2D u_layer;
    in vec2 v_uv;
    out vec4 frag_color;

    void main()
    {
        vec4 pixel = texture(u_layer, v_uv);
        if (pixel.a < 0.5)
        {
            discard;
        }
        frag_color = pixel;
    }
    )GLSL";

    template <typename Function>
    bool load_gl_function(Function& function, const char* name)
    {

        function = reinterpret_cast<Function>(glfwGetProcAddress(name));
        return function != nullptr;
    }

    bool decode_wic_pixels(IWICImagingFactory* factory,
                           const std::filesystem::path& path,
                           REFWICPixelFormatGUID target_format,
                           UINT bytes_per_pixel,
                           UINT& width,
                           UINT& height,
                           std::vector<BYTE>& pixels)
    {

        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;

        HRESULT result = factory->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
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
            width <= std::numeric_limits<UINT>::max() / bytes_per_pixel &&
            static_cast<std::uint64_t>(width) * height <=
                static_cast<std::uint64_t>(std::numeric_limits<UINT>::max() / bytes_per_pixel) &&
            static_cast<std::uint64_t>(width) * height <=
                static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max() / bytes_per_pixel) &&
            static_cast<std::uint64_t>(width) * height <= kMaximumScenePixels)
        {

            result = factory->CreateFormatConverter(&converter);
        }
        else if (SUCCEEDED(result))
        {

            result = E_INVALIDARG;
        }
        if (SUCCEEDED(result))
        {

            result = converter->Initialize(frame.Get(), target_format,
                                           WICBitmapDitherTypeNone, nullptr, 0.0,
                                           WICBitmapPaletteTypeCustom);
        }
        if (SUCCEEDED(result))
        {

            const UINT stride = width * bytes_per_pixel;
            pixels.resize(static_cast<std::size_t>(stride) * height);
            result = converter->CopyPixels(nullptr, stride,
                                           static_cast<UINT>(pixels.size()), pixels.data());
        }
        if (FAILED(result))
        {

            app_log("manga-scene", "WIC could not decode '%ls': 0x%08lX",
                    path.c_str(), static_cast<unsigned long>(result));
            return false;
        }

        return true;
    }

    GLuint compile_shader(GLenum type, const char* source)
    {

        const GLuint shader = g_gl.create_shader(type);
        if (!shader)
        {

            g_renderer_error = "Could not create the manga scene shader.";
            return 0;
        }

        g_gl.shader_source(shader, 1, &source, nullptr);
        g_gl.compile_shader(shader);
        GLint compiled = GL_FALSE;
        g_gl.get_shader_iv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled != GL_TRUE)
        {

            char log[2048] = {};
            GLsizei written = 0;
            g_gl.get_shader_info_log(shader, sizeof(log) - 1, &written, log);
            g_renderer_error = log[0] ? log : "Manga scene shader compilation failed.";
            g_gl.delete_shader(shader);
            return 0;
        }

        return shader;
    }

    bool initialize_renderer(void)
    {

        if (g_renderer_initialized)
        {

            return true;
        }
        if (g_renderer_failed)
        {

            return false;
        }

        const bool functions_loaded =
            load_gl_function(g_gl.create_shader, "glCreateShader") &&
            load_gl_function(g_gl.shader_source, "glShaderSource") &&
            load_gl_function(g_gl.compile_shader, "glCompileShader") &&
            load_gl_function(g_gl.get_shader_iv, "glGetShaderiv") &&
            load_gl_function(g_gl.get_shader_info_log, "glGetShaderInfoLog") &&
            load_gl_function(g_gl.delete_shader, "glDeleteShader") &&
            load_gl_function(g_gl.create_program, "glCreateProgram") &&
            load_gl_function(g_gl.attach_shader, "glAttachShader") &&
            load_gl_function(g_gl.link_program, "glLinkProgram") &&
            load_gl_function(g_gl.get_program_iv, "glGetProgramiv") &&
            load_gl_function(g_gl.get_program_info_log, "glGetProgramInfoLog") &&
            load_gl_function(g_gl.delete_program, "glDeleteProgram") &&
            load_gl_function(g_gl.use_program, "glUseProgram") &&
            load_gl_function(g_gl.get_uniform_location, "glGetUniformLocation") &&
            load_gl_function(g_gl.uniform_1i, "glUniform1i") &&
            load_gl_function(g_gl.uniform_1f, "glUniform1f") &&
            load_gl_function(g_gl.uniform_2f, "glUniform2f") &&
            load_gl_function(g_gl.uniform_3f, "glUniform3f") &&
            load_gl_function(g_gl.uniform_4f, "glUniform4f") &&
            load_gl_function(g_gl.gen_vertex_arrays, "glGenVertexArrays") &&
            load_gl_function(g_gl.bind_vertex_array, "glBindVertexArray") &&
            load_gl_function(g_gl.delete_vertex_arrays, "glDeleteVertexArrays") &&
            load_gl_function(g_gl.active_texture, "glActiveTexture");
        load_gl_function(g_gl.blend_func_separate, "glBlendFuncSeparate");
        if (!functions_loaded)
        {

            g_renderer_error = "Required OpenGL shader or vertex-array functions are unavailable.";
            g_renderer_failed = true;
            app_log("manga-scene", "%s", g_renderer_error.c_str());
            return false;
        }

        const GLuint vertex = compile_shader(GL_VERTEX_SHADER, kVertexShader);
        const GLuint fragment = vertex ? compile_shader(GL_FRAGMENT_SHADER, kFragmentShader) : 0;
        if (!vertex || !fragment)
        {

            if (vertex) g_gl.delete_shader(vertex);
            if (fragment) g_gl.delete_shader(fragment);
            g_renderer_failed = true;
            app_log("manga-scene", "Shader setup failed: %s", g_renderer_error.c_str());
            return false;
        }

        g_program = g_gl.create_program();
        if (g_program)
        {

            g_gl.attach_shader(g_program, vertex);
            g_gl.attach_shader(g_program, fragment);
            g_gl.link_program(g_program);
        }
        g_gl.delete_shader(vertex);
        g_gl.delete_shader(fragment);

        GLint linked = GL_FALSE;
        if (g_program)
        {

            g_gl.get_program_iv(g_program, GL_LINK_STATUS, &linked);
        }
        if (linked != GL_TRUE)
        {

            char log[2048] = {};
            GLsizei written = 0;
            if (g_program)
            {

                g_gl.get_program_info_log(g_program, sizeof(log) - 1, &written, log);
                g_gl.delete_program(g_program);
                g_program = 0;
            }
            g_renderer_error = log[0] ? log : "Manga scene shader linking failed.";
            g_renderer_failed = true;
            app_log("manga-scene", "Shader setup failed: %s", g_renderer_error.c_str());
            return false;
        }

        g_uniforms.layer = g_gl.get_uniform_location(g_program, "u_layer");
        g_uniforms.eye_position = g_gl.get_uniform_location(g_program, "u_eye_position");
        g_uniforms.eye_orientation = g_gl.get_uniform_location(g_program, "u_eye_orientation");
        g_uniforms.anchor_position = g_gl.get_uniform_location(g_program, "u_anchor_position");
        g_uniforms.anchor_orientation = g_gl.get_uniform_location(g_program, "u_anchor_orientation");
        g_uniforms.frustum = g_gl.get_uniform_location(g_program, "u_frustum");
        g_uniforms.plane_size = g_gl.get_uniform_location(g_program, "u_plane_size");
        g_uniforms.layer_distance = g_gl.get_uniform_location(g_program, "u_layer_distance");

        g_gl.gen_vertex_arrays(1, &g_vertex_array);
        if (!g_vertex_array)
        {

            g_gl.delete_program(g_program);
            g_program = 0;
            g_renderer_error = "Could not create the manga scene vertex array.";
            g_renderer_failed = true;
            app_log("manga-scene", "%s", g_renderer_error.c_str());
            return false;
        }

        g_renderer_initialized = true;
        app_log("manga-scene", "OpenGL manga layer renderer initialized");
        return true;
    }

    void delete_layer_textures(std::array<GLuint, kLayerCount>& textures)
    {

        for (GLuint& texture : textures)
        {

            if (texture != 0)
            {

                glDeleteTextures(1, &texture);
                texture = 0;
            }
        }
    }

}

bool manga_scene_renderer_open(const std::filesystem::path& source_path,
                               const std::filesystem::path& depth_path)
{

    if (source_path.empty() || depth_path.empty() || source_path == depth_path)
    {

        app_log("manga-scene", "Cannot open a 2.5D scene with empty or identical source/depth paths");
        return false;
    }
    if (!initialize_renderer())
    {

        return false;
    }

    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize_com = com_result == S_OK || com_result == S_FALSE;
    if (FAILED(com_result) && com_result != RPC_E_CHANGED_MODE)
    {

        app_log("manga-scene", "COM initialization failed: 0x%08lX",
                static_cast<unsigned long>(com_result));
        return false;
    }

    bool success = false;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
    UINT source_width = 0;
    UINT source_height = 0;
    UINT depth_width = 0;
    UINT depth_height = 0;
    std::vector<BYTE> source_pixels;
    std::vector<BYTE> depth_pixels;
    if (SUCCEEDED(result))
    {

        success = decode_wic_pixels(factory.Get(), source_path,
                                    GUID_WICPixelFormat32bppRGBA, 4,
                                    source_width, source_height, source_pixels);
    }
    if (success)
    {

        success = decode_wic_pixels(factory.Get(), depth_path,
                                    GUID_WICPixelFormat16bppGray, 2,
                                    depth_width, depth_height, depth_pixels);
    }
    if (success && (source_width != depth_width || source_height != depth_height))
    {

        app_log("manga-scene", "Source/depth dimensions do not match: source=%ux%u depth=%ux%u",
                source_width, source_height, depth_width, depth_height);
        success = false;
    }
    if (success && static_cast<std::uint64_t>(source_width) * source_height > kMaximumScenePixels)
    {

        app_log("manga-scene", "Source image is too large for the initial layer renderer: %ux%u",
                source_width, source_height);
        success = false;
    }
    if (success)
    {

        GLint maximum_texture_size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum_texture_size);
        if (maximum_texture_size > 0 &&
            (source_width > static_cast<UINT>(maximum_texture_size) ||
             source_height > static_cast<UINT>(maximum_texture_size)))
        {

            app_log("manga-scene", "Source image exceeds the GPU texture limit: %ux%u max=%d",
                    source_width, source_height, maximum_texture_size);
            success = false;
        }
    }

    if (success)
    {

        const std::size_t pixel_count = static_cast<std::size_t>(source_width) * source_height;
        std::array<std::vector<BYTE>, kLayerCount> layer_pixels;
        for (std::vector<BYTE>& layer : layer_pixels)
        {

            layer = source_pixels;
            for (std::size_t pixel = 0; pixel < pixel_count; ++pixel)
            {

                layer[pixel * 4 + 3] = 0;
            }
        }

        const auto* depth_values = reinterpret_cast<const std::uint16_t*>(depth_pixels.data());
        for (UINT y = 0; y < source_height; ++y)
        {

            for (UINT x = 0; x < source_width; ++x)
            {

                const std::size_t pixel = static_cast<std::size_t>(y) * source_width + x;
                const BYTE alpha = source_pixels[pixel * 4 + 3];
                if (alpha == 0)
                {

                    continue;
                }

                const int layer_index = std::min(
                    kLayerCount - 1,
                    static_cast<int>((static_cast<std::uint32_t>(depth_values[pixel]) *
                                      static_cast<std::uint32_t>(kLayerCount)) / 65536U));
                const int minimum_x = std::max(0, static_cast<int>(x) - kLayerMaskOverlapPixels);
                const int maximum_x = std::min(static_cast<int>(source_width) - 1,
                                               static_cast<int>(x) + kLayerMaskOverlapPixels);
                const int minimum_y = std::max(0, static_cast<int>(y) - kLayerMaskOverlapPixels);
                const int maximum_y = std::min(static_cast<int>(source_height) - 1,
                                               static_cast<int>(y) + kLayerMaskOverlapPixels);
                for (int overlap_y = minimum_y; overlap_y <= maximum_y; ++overlap_y)
                {

                    for (int overlap_x = minimum_x; overlap_x <= maximum_x; ++overlap_x)
                    {

                        const std::size_t overlap_pixel =
                            static_cast<std::size_t>(overlap_y) * source_width +
                            static_cast<std::size_t>(overlap_x);
                        BYTE& layer_alpha = layer_pixels[layer_index][overlap_pixel * 4 + 3];
                        layer_alpha = std::max(layer_alpha, alpha);
                    }
                }
            }
        }

        std::array<GLuint, kLayerCount> new_textures = {};
        GLint previous_texture = 0;
        GLint previous_active_texture = GL_TEXTURE0;
        GLint previous_unpack_alignment = 4;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
        g_gl.active_texture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment);
        while (glGetError() != GL_NO_ERROR)
        {
        }

        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (int layer = 0; layer < kLayerCount; ++layer)
        {

            glGenTextures(1, &new_textures[layer]);
            if (new_textures[layer] == 0)
            {

                success = false;
                break;
            }
            glBindTexture(GL_TEXTURE_2D, new_textures[layer]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                         static_cast<GLsizei>(source_width),
                         static_cast<GLsizei>(source_height), 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, layer_pixels[layer].data());
            if (glGetError() != GL_NO_ERROR)
            {

                success = false;
                break;
            }
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
        g_gl.active_texture(static_cast<GLenum>(previous_active_texture));

        if (success)
        {

            manga_scene_renderer_close();
            g_scene.loaded = true;
            g_scene.enabled = true;
            g_scene.width = static_cast<int>(source_width);
            g_scene.height = static_cast<int>(source_height);
            g_scene.depth_strength = kDefaultDepthStrengthMeters;
            g_scene.source_path = source_path;
            g_scene.depth_path = depth_path;
            g_scene.layer_textures = new_textures;
            app_log("manga-scene", "Prepared %d depth-separated layers for '%ls' (%ux%u, distance=%.2fm, depth=%.2fm)",
                    kLayerCount, source_path.c_str(), source_width, source_height,
                    kBaseDistanceMeters, g_scene.depth_strength);
        }
        else
        {

            delete_layer_textures(new_textures);
            app_log("manga-scene", "Could not upload all depth-separated layer textures");
        }
    }

    if (uninitialize_com)
    {

        CoUninitialize();
    }
    return success;
}

void manga_scene_renderer_close(void)
{

    delete_layer_textures(g_scene.layer_textures);
    g_scene = {};
}

void manga_scene_renderer_shutdown(void)
{

    manga_scene_renderer_close();
    if (g_vertex_array != 0 && g_gl.delete_vertex_arrays)
    {

        g_gl.delete_vertex_arrays(1, &g_vertex_array);
    }
    if (g_program != 0 && g_gl.delete_program)
    {

        g_gl.delete_program(g_program);
    }
    g_vertex_array = 0;
    g_program = 0;
    g_renderer_initialized = false;
    g_renderer_failed = false;
    g_renderer_error.clear();
    g_gl = {};
}

bool manga_scene_renderer_has_scene(void)
{

    return g_scene.loaded;
}

bool manga_scene_renderer_is_open_for_source(const std::filesystem::path& source_path)
{

    return g_scene.loaded && !source_path.empty() && g_scene.source_path == source_path;
}

bool manga_scene_renderer_is_enabled(void)
{

    return g_scene.loaded && g_scene.enabled;
}

void manga_scene_renderer_set_enabled(bool enabled)
{

    const bool next_enabled = g_scene.loaded && enabled;
    if (g_scene.enabled != next_enabled)
    {

        g_scene.enabled = next_enabled;
        app_log("manga-scene", "2.5D depth layers %s",
                g_scene.enabled ? "enabled" : "disabled; using flat image");
    }
}

float manga_scene_renderer_get_depth_strength(void)
{

    return g_scene.depth_strength;
}

void manga_scene_renderer_set_depth_strength(float strength)
{

    if (std::isfinite(strength))
    {

        g_scene.depth_strength = std::clamp(strength,
            kMinimumDepthStrengthMeters, kMaximumDepthStrengthMeters);
    }
}

namespace
{

    bool render_openxr_image_plane(bool layered_scene,
                                   unsigned int source_texture,
                                   int source_width,
                                   int source_height,
                                   int output_width,
                                   int output_height,
                                   const float eye_position[3],
                                   const float eye_orientation_xyzw[4],
                                   const float anchor_position[3],
                                   const float anchor_orientation_xyzw[4],
                                   float tan_left,
                                   float tan_right,
                                   float tan_down,
                                   float tan_up,
                                   float flat_zoom_scale,
                                   bool alpha_blend_enabled,
                                   bool preserve_existing_content)
    {

        if ((layered_scene && (!g_scene.loaded || !g_scene.enabled)) ||
            (!layered_scene && (!source_texture || source_width <= 0 || source_height <= 0)) ||
            output_width <= 0 || output_height <= 0 || !eye_position ||
            !eye_orientation_xyzw || !anchor_position || !anchor_orientation_xyzw ||
            !initialize_renderer())
        {

            return false;
        }

        GLint previous_program = 0;
        GLint previous_vertex_array = 0;
        GLint previous_active_texture = GL_TEXTURE0;
        GLint previous_texture = 0;
        GLint previous_blend_source = GL_SRC_ALPHA;
        GLint previous_blend_destination = GL_ONE_MINUS_SRC_ALPHA;
        GLint previous_blend_source_alpha = GL_SRC_ALPHA;
        GLint previous_blend_destination_alpha = GL_ONE_MINUS_SRC_ALPHA;
        GLint previous_viewport[4] = {};
        GLint previous_scissor_box[4] = {};
        GLfloat previous_clear_color[4] = {};
        GLboolean previous_color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
        const GLboolean previous_blend = glIsEnabled(GL_BLEND);
        const GLboolean previous_depth = glIsEnabled(GL_DEPTH_TEST);
        const GLboolean previous_cull = glIsEnabled(GL_CULL_FACE);
        const GLboolean previous_scissor = glIsEnabled(GL_SCISSOR_TEST);

        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vertex_array);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
        glGetIntegerv(GL_VIEWPORT, previous_viewport);
        glGetIntegerv(GL_SCISSOR_BOX, previous_scissor_box);
        glGetIntegerv(GL_BLEND_SRC_RGB, &previous_blend_source);
        glGetIntegerv(GL_BLEND_DST_RGB, &previous_blend_destination);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &previous_blend_source_alpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &previous_blend_destination_alpha);
        glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);
        glGetBooleanv(GL_COLOR_WRITEMASK, previous_color_mask);

        g_gl.active_texture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);

        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(0, 0, output_width, output_height);
        if (!preserve_existing_content)
        {
            glClearColor(0.0f, 0.0f, 0.0f, alpha_blend_enabled ? 0.0f : 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }

        if (alpha_blend_enabled)
        {

            glEnable(GL_BLEND);
            if (g_gl.blend_func_separate)
            {

                g_gl.blend_func_separate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                         GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            }
            else
            {

                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            }
        }
        else
        {

            glDisable(GL_BLEND);
        }

        g_gl.use_program(g_program);
        g_gl.bind_vertex_array(g_vertex_array);
        g_gl.uniform_1i(g_uniforms.layer, 0);
        g_gl.uniform_3f(g_uniforms.eye_position,
                        eye_position[0], eye_position[1], eye_position[2]);
        g_gl.uniform_4f(g_uniforms.eye_orientation,
                        eye_orientation_xyzw[0], eye_orientation_xyzw[1],
                        eye_orientation_xyzw[2], eye_orientation_xyzw[3]);
        g_gl.uniform_3f(g_uniforms.anchor_position,
                        anchor_position[0], anchor_position[1], anchor_position[2]);
        g_gl.uniform_4f(g_uniforms.anchor_orientation,
                        anchor_orientation_xyzw[0], anchor_orientation_xyzw[1],
                        anchor_orientation_xyzw[2], anchor_orientation_xyzw[3]);
        g_gl.uniform_4f(g_uniforms.frustum, tan_left, tan_right, tan_down, tan_up);

        const float aspect = layered_scene
            ? static_cast<float>(g_scene.width) / static_cast<float>(std::max(g_scene.height, 1))
            : static_cast<float>(source_width) / static_cast<float>(std::max(source_height, 1));
        const float base_width = kBaseHeightMeters * aspect;
        if (layered_scene)
        {

            for (int layer = 0; layer < kLayerCount; ++layer)
            {

                const float depth_center = (static_cast<float>(layer) + 0.5f) /
                                           static_cast<float>(kLayerCount);
                const float layer_distance = kBaseDistanceMeters -
                    (depth_center - 0.5f) * g_scene.depth_strength;
                const float layer_scale = layer_distance / kBaseDistanceMeters;
                g_gl.uniform_1f(g_uniforms.layer_distance, layer_distance);
                g_gl.uniform_2f(g_uniforms.plane_size,
                                base_width * layer_scale,
                                kBaseHeightMeters * layer_scale);
                glBindTexture(GL_TEXTURE_2D, g_scene.layer_textures[layer]);
                glDrawArrays(GL_TRIANGLES, 0, 6);
            }
        }
        else
        {

            const float zoom_scale = std::clamp(flat_zoom_scale, 0.25f, 4.0f);
            g_gl.uniform_1f(g_uniforms.layer_distance, kBaseDistanceMeters);
            g_gl.uniform_2f(g_uniforms.plane_size,
                            base_width * zoom_scale, kBaseHeightMeters * zoom_scale);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(source_texture));
            glDrawArrays(GL_TRIANGLES, 0, 6);
        }

        g_gl.use_program(static_cast<GLuint>(previous_program));
        g_gl.bind_vertex_array(static_cast<GLuint>(previous_vertex_array));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
        g_gl.active_texture(static_cast<GLenum>(previous_active_texture));
        glViewport(previous_viewport[0], previous_viewport[1],
                   previous_viewport[2], previous_viewport[3]);
        glScissor(previous_scissor_box[0], previous_scissor_box[1],
                  previous_scissor_box[2], previous_scissor_box[3]);
        glClearColor(previous_clear_color[0], previous_clear_color[1],
                     previous_clear_color[2], previous_clear_color[3]);
        glColorMask(previous_color_mask[0], previous_color_mask[1],
                    previous_color_mask[2], previous_color_mask[3]);
        if (g_gl.blend_func_separate)
        {

            g_gl.blend_func_separate(static_cast<GLenum>(previous_blend_source),
                                     static_cast<GLenum>(previous_blend_destination),
                                     static_cast<GLenum>(previous_blend_source_alpha),
                                     static_cast<GLenum>(previous_blend_destination_alpha));
        }
        else
        {

            glBlendFunc(static_cast<GLenum>(previous_blend_source),
                        static_cast<GLenum>(previous_blend_destination));
        }

        if (previous_blend) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
        if (previous_depth) glEnable(GL_DEPTH_TEST);
        else glDisable(GL_DEPTH_TEST);
        if (previous_cull) glEnable(GL_CULL_FACE);
        else glDisable(GL_CULL_FACE);
        if (previous_scissor) glEnable(GL_SCISSOR_TEST);
        else glDisable(GL_SCISSOR_TEST);

        return true;
    }

}

bool manga_scene_renderer_render_openxr_eye(int output_width,
                                             int output_height,
                                             const float eye_position[3],
                                             const float eye_orientation_xyzw[4],
                                             const float anchor_position[3],
                                             const float anchor_orientation_xyzw[4],
                                             float tan_left,
                                             float tan_right,
                                             float tan_down,
                                             float tan_up,
                                             bool alpha_blend_enabled,
                                             bool preserve_existing_content)
{

    return render_openxr_image_plane(true, 0, 0, 0,
                                     output_width, output_height,
                                     eye_position, eye_orientation_xyzw,
                                     anchor_position, anchor_orientation_xyzw,
                                     tan_left, tan_right, tan_down, tan_up,
                                     1.0f, alpha_blend_enabled, preserve_existing_content);
}

bool manga_scene_renderer_render_flat_openxr_eye(unsigned int source_texture,
                                                  int source_width,
                                                  int source_height,
                                                  int output_width,
                                                  int output_height,
                                                  const float eye_position[3],
                                                  const float eye_orientation_xyzw[4],
                                                  const float anchor_position[3],
                                                  const float anchor_orientation_xyzw[4],
                                                  float tan_left,
                                                  float tan_right,
                                                  float tan_down,
                                                  float tan_up,
                                                  float zoom_scale,
                                                  bool alpha_blend_enabled,
                                                  bool preserve_existing_content)
{

    return render_openxr_image_plane(false, source_texture, source_width, source_height,
                                     output_width, output_height,
                                     eye_position, eye_orientation_xyzw,
                                     anchor_position, anchor_orientation_xyzw,
                                     tan_left, tan_right, tan_down, tan_up,
                                     zoom_scale, alpha_blend_enabled, preserve_existing_content);
}
