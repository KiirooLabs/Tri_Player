/*
 * Tri_Player - OpenGL video projection and AR compositing renderer.
 *
 * Renders desktop previews and individual VR eye views for the selected video
 * layout, including projection controls, chroma-key transparency, and the
 * background-color sampling tools used by the AR controls.
 *
 * Notes:
 * - All rendering, texture sampling, and framebuffer operations require the
 *   thread that owns the current OpenGL context.
 * - OpenXR session lifecycle and headset frame submission live in vr_session.cpp.
 */
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <GL/gl.h>

#include "media/vr_preview.h"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif
#ifndef GL_DRAW_FRAMEBUFFER_BINDING
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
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
#ifndef GL_ACTIVE_TEXTURE
#define GL_ACTIVE_TEXTURE 0x84E0
#endif
#ifndef GL_TEXTURE_BINDING_2D
#define GL_TEXTURE_BINDING_2D 0x8069
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#endif
#ifndef GL_TRIANGLES
#define GL_TRIANGLES 0x0004
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif

namespace
{

    constexpr float kPi = 3.14159265358979323846f;

    struct GlFunctions
    {

        using GenFramebuffers = void(APIENTRY*)(GLsizei, GLuint*);
        using BindFramebuffer = void(APIENTRY*)(GLenum, GLuint);
        using FramebufferTexture2D = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
        using CheckFramebufferStatus = GLenum(APIENTRY*)(GLenum);
        using DeleteFramebuffers = void(APIENTRY*)(GLsizei, const GLuint*);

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

        GenFramebuffers gen_framebuffers = nullptr;
        BindFramebuffer bind_framebuffer = nullptr;
        FramebufferTexture2D framebuffer_texture_2d = nullptr;
        CheckFramebufferStatus check_framebuffer_status = nullptr;
        DeleteFramebuffers delete_framebuffers = nullptr;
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
    };

    struct PreviewUniforms
    {

        GLint source = -1;
        GLint projection = -1;
        GLint stereo = -1;
        GLint stereo_horizontal_offset = -1;
        GLint stereo_swap_eyes = -1;
        GLint source_size = -1;
        GLint source_aspect = -1;
        GLint content_fov = -1;
        GLint yaw = -1;
        GLint pitch = -1;
        GLint camera_fov = -1;
        GLint eye_view_aspect = -1;
        GLint output_size = -1;
        GLint eye_override = -1;
        GLint xr_view = -1;
        GLint xr_frustum = -1;
        GLint view_orientation = -1;
        GLint flat_world_orientation = -1;
        GLint flat_world_locked = -1;
        GLint alpha_blend = -1;
        GLint environment_background = -1;
        GLint environment_background_enabled = -1;
        GLint chroma_key_enabled = -1;
        GLint sampling_cursor_uv = -1;
        GLint sampling_cursor_active = -1;
        GLint chroma_key_color = -1;
        GLint chroma_key_samples[3] = {-1, -1, -1};
        GLint chroma_key_sample_radii[3] = {-1, -1, -1};
        GLint chroma_key_sample_count = -1;
        GLint chroma_key_threshold = -1;
        GLint chroma_key_softness = -1;
        GLint key_mask = -1;
        GLint key_mask_texel_size = -1;
        GLint edge_connected = -1;
        GLint spill_suppression = -1;
        GLint matte_preview = -1;
    };

    struct KeyMaskUniforms
    {

        GLint source = -1;
        GLint mask_input = -1;
        GLint mask_size = -1;
        GLint source_size = -1;
        GLint source_aspect = -1;
        GLint key_color = -1;
        GLint key_samples[3] = {-1, -1, -1};
        GLint key_sample_radii[3] = {-1, -1, -1};
        GLint key_sample_count = -1;
        GLint threshold = -1;
        GLint softness = -1;
        GLint stereo = -1;
        GLint projection = -1;
        GLint seed_pass = -1;
    };

    GlFunctions g_gl;
    PreviewUniforms g_uniforms;
    KeyMaskUniforms g_mask_uniforms;
    VrChromaKeySettings g_chroma_key_settings;
    GLuint g_program = 0;
    GLuint g_mask_program = 0;
    GLuint g_vao = 0;
    GLuint g_output_texture = 0;
    GLuint g_output_framebuffer = 0;
    int g_output_width = 0;
    int g_output_height = 0;
    GLuint g_key_mask_textures[2] = {};
    GLuint g_key_mask_framebuffers[2] = {};
    int g_key_mask_width = 0;
    int g_key_mask_height = 0;
    int g_key_mask_texture_index = 0;
    GLuint g_last_source_texture = 0;
    int g_last_source_width = 0;
    int g_last_source_height = 0;
    VideoFormat g_last_source_format = {};
    GLuint g_edge_sample_framebuffer = 0;
    float g_color_sampling_cursor_uv[2] = {0.5f, 0.5f};
    bool g_color_sampling_cursor_active = false;
    std::chrono::steady_clock::time_point g_last_mask_update = {};
    GLuint g_last_mask_source_texture = 0;
    VrChromaKeySettings g_last_mask_settings = {};
    bool g_key_mask_ready = false;
    bool g_initialized = false;
    bool g_failed = false;
    std::string g_error;

    unsigned long long g_render_calls = 0;
    double g_render_total_ms = 0.0;
    double g_render_max_ms = 0.0;
    std::chrono::steady_clock::time_point g_stats_start = {};

    const char* kVertexShader = R"GLSL(#version 130
    void main()
    {

        vec2 p;
        if (gl_VertexID == 0) p = vec2(-1.0, -1.0);
        else if (gl_VertexID == 1) p = vec2( 3.0, -1.0);
        else p = vec2(-1.0,  3.0);
        gl_Position = vec4(p, 0.0, 1.0);
    }
    )GLSL";

    const char* kFragmentShader = R"GLSL(#version 130
    uniform sampler2D u_source;
    uniform int u_projection;
    uniform int u_stereo;
    uniform float u_stereo_horizontal_offset;
    uniform int u_stereo_swap_eyes;
    uniform vec2 u_source_size;
    uniform float u_source_aspect;
    uniform float u_content_fov;
    uniform float u_yaw;
    uniform float u_pitch;
    uniform float u_camera_fov;
    uniform float u_eye_view_aspect;
    uniform vec2 u_output_size;
    uniform int u_eye_override;
    uniform int u_xr_view;
    uniform vec4 u_xr_frustum;
    uniform vec4 u_view_orientation;
    uniform vec4 u_flat_world_orientation;
    uniform int u_flat_world_locked;
    uniform int u_alpha_blend;
    uniform sampler2D u_environment_background;
    uniform int u_environment_background_enabled;
    uniform int u_chroma_key_enabled;
    uniform vec2 u_sampling_cursor_uv;
    uniform int u_sampling_cursor_active;
    uniform vec3 u_chroma_key_color;
    uniform vec3 u_chroma_key_samples[3];
    uniform float u_chroma_key_sample_radii[3];
    uniform int u_chroma_key_sample_count;
    uniform float u_chroma_key_threshold;
    uniform float u_chroma_key_softness;
    uniform sampler2D u_key_mask;
    uniform vec2 u_key_mask_texel_size;
    uniform int u_edge_connected;
    uniform float u_spill_suppression;
    uniform int u_matte_preview;
    out vec4 frag_color;

    const float PI = 3.14159265358979323846;

    float key_color_distance(vec3 color, vec3 key_color)
    {

        vec3 d = color - key_color;
        float y = dot(d, vec3(0.299, 0.587, 0.114));
        float cb = (d.b - y) * 0.564;
        float cr = (d.r - y) * 0.713;
        return length(vec3(y * 0.65, cb * 1.35, cr * 1.35));
    }

    float key_color_distance_to_active_samples(vec3 color, out vec3 nearest_key_color)
    {

        nearest_key_color = u_chroma_key_color;
        float nearest_distance = key_color_distance(color, u_chroma_key_color);
        
        if (u_chroma_key_sample_count > 0)
        {

            nearest_distance = 1.0e6;
            
            for (int i = 0; i < 3; ++i)
            {

                if (i < u_chroma_key_sample_count)
                {

                    float distance_to_sample = max(
                        key_color_distance(color, u_chroma_key_samples[i]) - u_chroma_key_sample_radii[i],
                        0.0);
                    if (distance_to_sample < nearest_distance)
                    {

                        nearest_distance = distance_to_sample;
                        nearest_key_color = u_chroma_key_samples[i];
                    }
                }
            }
        }

        return nearest_distance;
    }

    vec4 quat_multiply(vec4 a, vec4 b)
    {

        return vec4(a.w * b.xyz + b.w * a.xyz + cross(a.xyz, b.xyz),
                    a.w * b.w - dot(a.xyz, b.xyz));
    }

    vec3 quat_rotate(vec4 q, vec3 v)
    {

        return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
    }

    vec4 sample_environment_background(vec3 direction)
    {

        direction = normalize(direction);
        float longitude = atan(direction.x, -direction.z);
        float latitude = asin(clamp(direction.y, -1.0, 1.0));
        vec2 uv = vec2(longitude / (2.0 * PI) + 0.5, 0.5 - latitude / PI);
        return texture(u_environment_background, uv);
    }

    vec3 apply_equirectangular_zoom(vec3 direction, float zoom_scale)
    {

        float radial_length = length(direction.xy);
        float polar_angle = acos(clamp(-direction.z, -1.0, 1.0));
        float zoomed_polar_angle = 2.0 * atan(tan(polar_angle * 0.5) * zoom_scale);

        if (radial_length < 0.000001)
        {

            return direction.z < 0.0 ? vec3(0.0, 0.0, -1.0) : vec3(0.0, 0.0, 1.0);
        }

        vec2 radial_direction = direction.xy / radial_length;
        return normalize(vec3(radial_direction * sin(zoomed_polar_angle),
                            -cos(zoomed_polar_angle)));
    }

    void main()
    {

        vec2 screen = gl_FragCoord.xy / u_output_size;
        int eye = u_eye_override >= 0 ? u_eye_override : (screen.x < 0.5 ? 0 : 1);
        vec2 local_uv = u_eye_override >= 0
            ? screen
            : vec2(eye == 0 ? screen.x * 2.0 : (screen.x - 0.5) * 2.0, screen.y);

        vec3 ray;
        vec3 environment_ray = vec3(0.0, 0.0, -1.0);

        float flat_screen_zoom_scale = 1.0;

        float equirectangular_zoom_scale = 1.0;
        float fisheye_zoom_scale = 1.0;

        bool flat_world_lock_active = u_xr_view != 0 && u_flat_world_locked != 0 &&
                                    u_projection == 0;
        if (u_xr_view != 0)
        {

            float zoom_scale = tan(radians(clamp(u_camera_fov, 35.0, 120.0)) * 0.5) / tan(radians(90.0) * 0.5);
            vec2 frustum_xy = vec2(mix(u_xr_frustum.x, u_xr_frustum.y, local_uv.x),
                                mix(u_xr_frustum.z, u_xr_frustum.w, local_uv.y));
            environment_ray = quat_rotate(u_view_orientation, normalize(vec3(frustum_xy, -1.0)));

            if (flat_world_lock_active)
            {

                ray = normalize(vec3(frustum_xy, -1.0));
                vec4 inverse_screen = vec4(-u_flat_world_orientation.xyz, u_flat_world_orientation.w);
                vec4 screen_relative_view = quat_multiply(inverse_screen, u_view_orientation);
                ray = quat_rotate(screen_relative_view, ray);
                flat_screen_zoom_scale = zoom_scale;
            }
            else
            {

                if (u_projection == 2)
                {

                    ray = normalize(vec3(frustum_xy, -1.0));
                    equirectangular_zoom_scale = zoom_scale;
                }
                else if (u_projection == 1)
                {

                    ray = normalize(vec3(frustum_xy, -1.0));
                    fisheye_zoom_scale = zoom_scale;
                }
                else
                {

                    ray = normalize(vec3(frustum_xy * zoom_scale, -1.0));
                }

                ray = quat_rotate(u_view_orientation, ray);

                float cy = cos(u_yaw);
                float sy = sin(u_yaw);
                ray = vec3(cy * ray.x + sy * ray.z, ray.y, -sy * ray.x + cy * ray.z);
                float cp = cos(u_pitch);
                float sp = sin(u_pitch);
                ray = vec3(ray.x, cp * ray.y - sp * ray.z, sp * ray.y + cp * ray.z);
            }
        }
        else
        {

            float half_camera = tan(radians(clamp(u_camera_fov, 35.0, 120.0)) * 0.5);
            float ray_x = (local_uv.x * 2.0 - 1.0) * u_eye_view_aspect * half_camera;
            float ray_y = (0.5 - local_uv.y) * 2.0 * half_camera;
            ray = normalize(vec3(ray_x, ray_y, -1.0));

            float cy = cos(u_yaw);
            float sy = sin(u_yaw);
            ray = vec3(cy * ray.x + sy * ray.z, ray.y, -sy * ray.x + cy * ray.z);
            float cp = cos(u_pitch);
            float sp = sin(u_pitch);
            ray = vec3(ray.x, cp * ray.y - sp * ray.z, sp * ray.y + cp * ray.z);
        }

        vec2 uv = vec2(-1.0, -1.0);
        bool valid = true;

        if (u_projection == 0)
        {

            if (ray.z >= -0.00001)
            {

                valid = false;
            }
            else
            {
                float depth = -ray.z;
                vec2 screen_position = vec2(ray.x / depth, ray.y / depth);
                if (flat_world_lock_active)
                {

                    screen_position *= flat_screen_zoom_scale;
                }
                uv = vec2(0.5 + screen_position.x / max(u_source_aspect, 0.01),
                        0.5 - screen_position.y);
            }
        }
        else if (u_projection == 1)
        {

            float theta = acos(clamp(-ray.z, -1.0, 1.0)) * fisheye_zoom_scale;
            float half_fov = radians(max(u_content_fov, 1.0)) * 0.5;
            float radial = theta / half_fov * 0.5;
            float xy_length = length(ray.xy);
            
            if (theta > half_fov || radial > 0.5 || xy_length < 0.000001)
            {

                if (theta < 0.000001)
                {

                    uv = vec2(0.5, 0.5);
                }
                else
                {

                    valid = false;
                }
            }
            else
            {

                vec2 direction = ray.xy / xy_length;
                float x_scale = min(1.0, 1.0 / max(u_source_aspect, 0.01));
                float y_scale = min(1.0, max(u_source_aspect, 0.01));
                uv = vec2(0.5 + direction.x * radial * x_scale,
                        0.5 - direction.y * radial * y_scale);
            }
        }
        else if (u_projection == 2)
        {

            vec3 panorama_ray = apply_equirectangular_zoom(ray, equirectangular_zoom_scale);
            float longitude = atan(panorama_ray.x, -panorama_ray.z);
            float latitude = asin(clamp(panorama_ray.y, -1.0, 1.0));
            float content_fov = radians(clamp(u_content_fov, 1.0, 360.0));
            
            if (abs(longitude) > content_fov * 0.5)
            {

                valid = false;
            }
            else
            {

                uv = vec2(longitude / content_fov + 0.5, 0.5 - latitude / PI);
            }
        }
        else
        {

            vec3 a = abs(ray);
            float face = 0.0;
            vec2 face_uv = vec2(0.5, 0.5);

            if (a.x >= a.y && a.x >= a.z)
            {

                if (ray.x >= 0.0)
                {

                    face = 0.0;
                    face_uv = vec2(-ray.z, ray.y) / a.x * 0.5 + 0.5;
                }
                else
                {

                    face = 1.0;
                    face_uv = vec2(ray.z, ray.y) / a.x * 0.5 + 0.5;
                }
            }
            else if (a.y >= a.x && a.y >= a.z)
            {

                if (ray.y >= 0.0)
                {

                    face = 2.0;
                    face_uv = vec2(ray.x, -ray.z) / a.y * 0.5 + 0.5;
                }
                else
                {

                    face = 3.0;
                    face_uv = vec2(ray.x, ray.z) / a.y * 0.5 + 0.5;
                }
            }
            else
            {

                if (ray.z >= 0.0)
                {

                    face = 4.0;
                    face_uv = vec2(ray.x, ray.y) / a.z * 0.5 + 0.5;
                }
                else
                {

                    face = 5.0;
                    face_uv = vec2(-ray.x, ray.y) / a.z * 0.5 + 0.5;
                }
            }

            uv = (vec2(mod(face, 3.0), floor(face / 3.0)) + face_uv) / vec2(3.0, 2.0);
        }

        if (!valid || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        {

            if (u_xr_view != 0 && u_environment_background_enabled != 0)
            {
                vec4 background_pixel = sample_environment_background(environment_ray);
                frag_color = vec4(background_pixel.rgb, 1.0);
            }
            else
            {
                frag_color = vec4(0.0, 0.0, 0.0,
                                (u_xr_view != 0 && u_alpha_blend != 0) ? 0.0 : 1.0);
            }
            return;
        }

        vec2 source_local_uv = uv;

        if (u_stereo == 1)
        {

            int source_eye = u_stereo_swap_eyes != 0 ? 1 - eye : eye;
            float eye_min = float(source_eye) * 0.5;
            float eye_max = eye_min + 0.5;
            uv.x = uv.x * 0.5 + eye_min;

            // Positive correction moves the left-eye picture left and the right-eye
            // picture right, reducing excessive crossed disparity in some SBS sources.
            float eye_shift = clamp(u_stereo_horizontal_offset, -0.50, 0.50) * 0.5;
            uv.x += eye == 0 ? eye_shift : -eye_shift;

            float half_texel = 0.5 / max(u_source_size.x, 1.0);
            if (uv.x < eye_min + half_texel || uv.x > eye_max - half_texel)
            {

                // The alignment shift moved this sample outside the selected eye.
                // Do not clamp it to the border texel, which smears that pixel
                // across the unused edge of the eye image.
                valid = false;
            }
            else
            {

                uv.x = clamp(uv.x, eye_min + half_texel, eye_max - half_texel);
            }
        }
        else if (u_stereo == 2)
        {

            float eye_min = float(eye) * 0.5;
            float eye_max = eye_min + 0.5;
            uv.y = uv.y * 0.5 + eye_min;
            float half_texel = 0.5 / max(u_source_size.y, 1.0);
            uv.y = clamp(uv.y, eye_min + half_texel, eye_max - half_texel);
        }

        if (!valid)
        {

            // Shifted SBS regions outside the source eye are empty, not edge pixels.
            if (u_xr_view != 0 && u_environment_background_enabled != 0)
            {
                vec4 background_pixel = sample_environment_background(environment_ray);
                frag_color = vec4(background_pixel.rgb, 1.0);
            }
            else
            {
                frag_color = vec4(0.0, 0.0, 0.0,
                                (u_xr_view != 0 && u_alpha_blend != 0) ? 0.0 : 1.0);
            }
            return;
        }

        vec4 video_pixel = texture(u_source, uv);

        if (u_xr_view != 0 && u_alpha_blend != 0 && u_chroma_key_enabled != 0)
        {

            vec3 nearest_key_color = u_chroma_key_color;
            float key_distance = key_color_distance_to_active_samples(video_pixel.rgb, nearest_key_color);
            float key_edge = max(u_chroma_key_softness, 0.0001);
            float color_alpha = smoothstep(u_chroma_key_threshold,
                                        u_chroma_key_threshold + key_edge,
                                        key_distance);
            float output_alpha = color_alpha;
            if (u_edge_connected != 0)
            {

                vec2 texel = u_key_mask_texel_size;
                float connected_background = texture(u_key_mask, uv).g * 4.0;
                connected_background += texture(u_key_mask, uv + vec2(-texel.x, 0.0)).g * 2.0;
                connected_background += texture(u_key_mask, uv + vec2( texel.x, 0.0)).g * 2.0;
                connected_background += texture(u_key_mask, uv + vec2(0.0, -texel.y)).g * 2.0;
                connected_background += texture(u_key_mask, uv + vec2(0.0,  texel.y)).g * 2.0;
                connected_background += texture(u_key_mask, uv + vec2(-texel.x, -texel.y)).g;
                connected_background += texture(u_key_mask, uv + vec2( texel.x, -texel.y)).g;
                connected_background += texture(u_key_mask, uv + vec2(-texel.x,  texel.y)).g;
                connected_background += texture(u_key_mask, uv + vec2( texel.x,  texel.y)).g;
                connected_background *= 1.0 / 16.0;
                output_alpha = mix(1.0, color_alpha, clamp(connected_background, 0.0, 1.0));
            }

            vec3 output_rgb = video_pixel.rgb;
            if (u_spill_suppression > 0.001 && output_alpha > 0.02 && output_alpha < 0.995)
            {

                vec3 unkeyed = (video_pixel.rgb - nearest_key_color * (1.0 - output_alpha)) /
                            max(output_alpha, 0.08);
                output_rgb = mix(video_pixel.rgb, clamp(unkeyed, 0.0, 1.0),
                                clamp(u_spill_suppression, 0.0, 1.0));
            }

            if (u_matte_preview != 0)
            {

                frag_color = vec4(vec3(output_alpha), 1.0);
            }
            else
            {

                frag_color = vec4(output_rgb, output_alpha);
            }
        }
        else
        {

            frag_color = vec4(video_pixel.rgb, 1.0);
        }

        if (u_xr_view != 0 && u_sampling_cursor_active != 0)
        {

            vec2 cursor_delta = vec2((source_local_uv.x - u_sampling_cursor_uv.x) *
                                    max(u_source_aspect, 0.01),
                                    source_local_uv.y - u_sampling_cursor_uv.y);
            float cursor_distance = length(cursor_delta);
            float cursor_aa = max(fwidth(cursor_distance), 0.0007);
            // Match the standard VR bar pointer: a white center dot and dark outer ring.
            float pointer_outer = 1.0 - smoothstep(0.010 - cursor_aa,
                                                0.010 + cursor_aa, cursor_distance);
            float pointer_inner = 1.0 - smoothstep(0.008 - cursor_aa,
                                                0.008 + cursor_aa, cursor_distance);
            float pointer_center = 1.0 - smoothstep(0.0045 - cursor_aa,
                                                    0.0045 + cursor_aa, cursor_distance);
            float pointer_rim = clamp(pointer_outer - pointer_inner, 0.0, 1.0);
            frag_color.rgb = mix(frag_color.rgb, vec3(0.025, 0.030, 0.038), pointer_rim * 0.95);
            frag_color.rgb = mix(frag_color.rgb, vec3(1.0), pointer_center);
            frag_color.a = max(frag_color.a, max(pointer_rim, pointer_center));
        }

        if (u_xr_view != 0 && u_alpha_blend != 0)
        {

            frag_color.rgb *= frag_color.a;
        }
    }
    )GLSL";

    const char* kKeyMaskFragmentShader = R"GLSL(#version 130
    uniform sampler2D u_source;
    uniform sampler2D u_mask_input;
    uniform vec2 u_mask_size;
    uniform vec2 u_source_size;
    uniform float u_source_aspect;
    uniform vec3 u_key_color;
    uniform vec3 u_key_samples[3];
    uniform float u_key_sample_radii[3];
    uniform int u_key_sample_count;
    uniform float u_threshold;
    uniform float u_softness;
    uniform int u_stereo;
    uniform int u_projection;
    uniform int u_seed_pass;
    out vec4 frag_color;

    float key_color_distance(vec3 color, vec3 key_color)
    {

        vec3 d = color - key_color;
        float y = dot(d, vec3(0.299, 0.587, 0.114));
        float cb = (d.b - y) * 0.564;
        float cr = (d.r - y) * 0.713;
        return length(vec3(y * 0.65, cb * 1.35, cr * 1.35));
    }

    float key_color_distance_to_active_samples(vec3 color)
    {

        float nearest_distance = key_color_distance(color, u_key_color);
        if (u_key_sample_count > 0)
        {

            nearest_distance = 1.0e6;
            for (int i = 0; i < 3; ++i)
            {

                if (i < u_key_sample_count)
                    nearest_distance = min(nearest_distance,
                        max(key_color_distance(color, u_key_samples[i]) - u_key_sample_radii[i], 0.0));
            }
        }
        return nearest_distance;
    }

    void main()
    {

        vec2 uv = gl_FragCoord.xy / u_mask_size;
        if (u_seed_pass != 0)
        {

            vec3 color = texture(u_source, uv).rgb;
            float distance_to_key = key_color_distance_to_active_samples(color);
            float edge_softness = max(u_softness, 0.002);
            float candidate = 1.0 - smoothstep(u_threshold + edge_softness,
                                            u_threshold + edge_softness * 2.0,
                                            distance_to_key);

            vec2 edge = 2.5 / u_mask_size;
            bool on_boundary = false;
            vec2 local_uv = uv;

            if (u_stereo == 1) local_uv.x = fract(uv.x * 2.0);
            if (u_stereo == 2) local_uv.y = fract(uv.y * 2.0);
            if (u_projection == 1)
            {

                float x_scale = min(1.0, 1.0 / max(u_source_aspect, 0.01));
                float y_scale = min(1.0, max(u_source_aspect, 0.01));
                vec2 ellipse_uv = (local_uv - vec2(0.5)) / (0.5 * vec2(x_scale, y_scale));
                float radius = length(ellipse_uv);
                float ring_width = 3.0 * max(1.0 / (u_mask_size.x * x_scale),
                                            1.0 / (u_mask_size.y * y_scale));
                on_boundary = abs(radius - 1.0) <= ring_width;
            }
            else
            {

                on_boundary = uv.x <= edge.x || uv.x >= 1.0 - edge.x ||
                            uv.y <= edge.y || uv.y >= 1.0 - edge.y;

                if (u_stereo == 1) on_boundary = on_boundary || abs(uv.x - 0.5) <= edge.x;
                if (u_stereo == 2) on_boundary = on_boundary || abs(uv.y - 0.5) <= edge.y;
            }

            float reached = (candidate > 0.5 && on_boundary) ? 1.0 : 0.0;
            frag_color = vec4(candidate, reached, 0.0, 1.0);

            return;
        }

        vec2 step_uv = 1.0 / u_mask_size;
        vec4 center = texture(u_mask_input, uv);
        float reached = center.g;

        reached = max(reached, texture(u_mask_input, uv + vec2(-step_uv.x, -step_uv.y)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2( 0.0,       -step_uv.y)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2( step_uv.x, -step_uv.y)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2(-step_uv.x,  0.0)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2( step_uv.x,  0.0)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2(-step_uv.x,  step_uv.y)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2( 0.0,        step_uv.y)).g);
        reached = max(reached, texture(u_mask_input, uv + vec2( step_uv.x,  step_uv.y)).g);
        reached *= step(0.5, center.r);

        frag_color = vec4(center.r, reached, 0.0, 1.0);
    }
    )GLSL";

    void set_error(const char* message)
    {

        g_error = message ? message : "Unknown VR preview error.";
    }

    template<typename T>
    T load_gl_function(const char* name)
    {

        return reinterpret_cast<T>(glfwGetProcAddress(name));
    }

    bool load_functions(void)
    {

        g_gl.gen_framebuffers = load_gl_function<GlFunctions::GenFramebuffers>("glGenFramebuffers");
        g_gl.bind_framebuffer = load_gl_function<GlFunctions::BindFramebuffer>("glBindFramebuffer");
        g_gl.framebuffer_texture_2d = load_gl_function<GlFunctions::FramebufferTexture2D>("glFramebufferTexture2D");
        g_gl.check_framebuffer_status = load_gl_function<GlFunctions::CheckFramebufferStatus>("glCheckFramebufferStatus");
        g_gl.delete_framebuffers = load_gl_function<GlFunctions::DeleteFramebuffers>("glDeleteFramebuffers");
        g_gl.create_shader = load_gl_function<GlFunctions::CreateShader>("glCreateShader");
        g_gl.shader_source = load_gl_function<GlFunctions::ShaderSource>("glShaderSource");
        g_gl.compile_shader = load_gl_function<GlFunctions::CompileShader>("glCompileShader");
        g_gl.get_shader_iv = load_gl_function<GlFunctions::GetShaderiv>("glGetShaderiv");
        g_gl.get_shader_info_log = load_gl_function<GlFunctions::GetShaderInfoLog>("glGetShaderInfoLog");
        g_gl.delete_shader = load_gl_function<GlFunctions::DeleteShader>("glDeleteShader");
        g_gl.create_program = load_gl_function<GlFunctions::CreateProgram>("glCreateProgram");
        g_gl.attach_shader = load_gl_function<GlFunctions::AttachShader>("glAttachShader");
        g_gl.link_program = load_gl_function<GlFunctions::LinkProgram>("glLinkProgram");
        g_gl.get_program_iv = load_gl_function<GlFunctions::GetProgramiv>("glGetProgramiv");
        g_gl.get_program_info_log = load_gl_function<GlFunctions::GetProgramInfoLog>("glGetProgramInfoLog");
        g_gl.delete_program = load_gl_function<GlFunctions::DeleteProgram>("glDeleteProgram");
        g_gl.use_program = load_gl_function<GlFunctions::UseProgram>("glUseProgram");
        g_gl.get_uniform_location = load_gl_function<GlFunctions::GetUniformLocation>("glGetUniformLocation");
        g_gl.uniform_1i = load_gl_function<GlFunctions::Uniform1i>("glUniform1i");
        g_gl.uniform_1f = load_gl_function<GlFunctions::Uniform1f>("glUniform1f");
        g_gl.uniform_2f = load_gl_function<GlFunctions::Uniform2f>("glUniform2f");
        g_gl.uniform_3f = load_gl_function<GlFunctions::Uniform3f>("glUniform3f");
        g_gl.uniform_4f = load_gl_function<GlFunctions::Uniform4f>("glUniform4f");
        g_gl.gen_vertex_arrays = load_gl_function<GlFunctions::GenVertexArrays>("glGenVertexArrays");
        g_gl.bind_vertex_array = load_gl_function<GlFunctions::BindVertexArray>("glBindVertexArray");
        g_gl.delete_vertex_arrays = load_gl_function<GlFunctions::DeleteVertexArrays>("glDeleteVertexArrays");
        g_gl.active_texture = load_gl_function<GlFunctions::ActiveTexture>("glActiveTexture");

        return g_gl.gen_framebuffers && g_gl.bind_framebuffer && g_gl.framebuffer_texture_2d &&
            g_gl.check_framebuffer_status && g_gl.delete_framebuffers && g_gl.create_shader &&
            g_gl.shader_source && g_gl.compile_shader && g_gl.get_shader_iv &&
            g_gl.get_shader_info_log && g_gl.delete_shader && g_gl.create_program &&
            g_gl.attach_shader && g_gl.link_program && g_gl.get_program_iv &&
            g_gl.get_program_info_log && g_gl.delete_program && g_gl.use_program &&
            g_gl.get_uniform_location && g_gl.uniform_1i && g_gl.uniform_1f && g_gl.uniform_2f &&
            g_gl.uniform_3f && g_gl.uniform_4f &&
            g_gl.gen_vertex_arrays && g_gl.bind_vertex_array && g_gl.delete_vertex_arrays &&
            g_gl.active_texture;
    }

    GLuint compile_shader(GLenum type, const char* source)
    {

        const GLuint shader = g_gl.create_shader(type);
        if (!shader)
        {

            set_error("Could not create a VR preview shader.");
            return 0;
        }

        g_gl.shader_source(shader, 1, &source, nullptr);
        g_gl.compile_shader(shader);
        GLint compiled = 0;
        g_gl.get_shader_iv(shader, GL_COMPILE_STATUS, &compiled);
        
        if (!compiled)
        {

            char log[2048] = {};
            GLsizei written = 0;
            g_gl.get_shader_info_log(shader, sizeof(log) - 1, &written, log);
            set_error(log[0] ? log : "VR preview shader compilation failed.");
            g_gl.delete_shader(shader);
            return 0;
        }

        return shader;
    }

    bool initialize_renderer(void)
    {

        if (g_initialized)
        {

            return true;
        }

        if (g_failed)
        {

            return false;
        }

        if (!load_functions())
        {

            set_error("Required OpenGL 3.0 shader/vertex-array functions are unavailable.");
            g_failed = true;
            app_log("vr", "Desktop preview unavailable: %s", g_error.c_str());

            return false;
        }

        const GLuint vertex = compile_shader(GL_VERTEX_SHADER, kVertexShader);
        const GLuint fragment = vertex ? compile_shader(GL_FRAGMENT_SHADER, kFragmentShader) : 0;
        if (!vertex || !fragment)
        {

            if (vertex) g_gl.delete_shader(vertex);
            if (fragment) g_gl.delete_shader(fragment);

            g_failed = true;
            app_log("vr", "Desktop preview shader setup failed: %s", g_error.c_str());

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

        GLint linked = 0;

        if (g_program) g_gl.get_program_iv(g_program, GL_LINK_STATUS, &linked);
        if (!g_program || !linked)
        {

            char log[2048] = {};
            GLsizei written = 0;
            if (g_program) g_gl.get_program_info_log(g_program, sizeof(log) - 1, &written, log);
            set_error(log[0] ? log : "VR preview shader link failed.");
            if (g_program) g_gl.delete_program(g_program);

            g_program = 0;
            g_failed = true;

            app_log("vr", "Desktop preview shader setup failed: %s", g_error.c_str());

            return false;
        }

        g_uniforms.source = g_gl.get_uniform_location(g_program, "u_source");
        g_uniforms.projection = g_gl.get_uniform_location(g_program, "u_projection");
        g_uniforms.stereo = g_gl.get_uniform_location(g_program, "u_stereo");
        g_uniforms.stereo_horizontal_offset = g_gl.get_uniform_location(g_program, "u_stereo_horizontal_offset");
        g_uniforms.stereo_swap_eyes = g_gl.get_uniform_location(g_program, "u_stereo_swap_eyes");
        g_uniforms.source_size = g_gl.get_uniform_location(g_program, "u_source_size");
        g_uniforms.source_aspect = g_gl.get_uniform_location(g_program, "u_source_aspect");
        g_uniforms.content_fov = g_gl.get_uniform_location(g_program, "u_content_fov");
        g_uniforms.yaw = g_gl.get_uniform_location(g_program, "u_yaw");
        g_uniforms.pitch = g_gl.get_uniform_location(g_program, "u_pitch");
        g_uniforms.camera_fov = g_gl.get_uniform_location(g_program, "u_camera_fov");
        g_uniforms.eye_view_aspect = g_gl.get_uniform_location(g_program, "u_eye_view_aspect");
        g_uniforms.output_size = g_gl.get_uniform_location(g_program, "u_output_size");
        g_uniforms.eye_override = g_gl.get_uniform_location(g_program, "u_eye_override");
        g_uniforms.xr_view = g_gl.get_uniform_location(g_program, "u_xr_view");
        g_uniforms.xr_frustum = g_gl.get_uniform_location(g_program, "u_xr_frustum");
        g_uniforms.view_orientation = g_gl.get_uniform_location(g_program, "u_view_orientation");
        g_uniforms.flat_world_orientation = g_gl.get_uniform_location(g_program, "u_flat_world_orientation");
        g_uniforms.flat_world_locked = g_gl.get_uniform_location(g_program, "u_flat_world_locked");
        g_uniforms.alpha_blend = g_gl.get_uniform_location(g_program, "u_alpha_blend");
        g_uniforms.environment_background = g_gl.get_uniform_location(g_program, "u_environment_background");
        g_uniforms.environment_background_enabled = g_gl.get_uniform_location(g_program, "u_environment_background_enabled");
        g_uniforms.chroma_key_enabled = g_gl.get_uniform_location(g_program, "u_chroma_key_enabled");
        g_uniforms.sampling_cursor_uv = g_gl.get_uniform_location(g_program, "u_sampling_cursor_uv");
        g_uniforms.sampling_cursor_active = g_gl.get_uniform_location(g_program, "u_sampling_cursor_active");
        g_uniforms.chroma_key_color = g_gl.get_uniform_location(g_program, "u_chroma_key_color");
        g_uniforms.chroma_key_samples[0] = g_gl.get_uniform_location(g_program, "u_chroma_key_samples[0]");
        g_uniforms.chroma_key_samples[1] = g_gl.get_uniform_location(g_program, "u_chroma_key_samples[1]");
        g_uniforms.chroma_key_samples[2] = g_gl.get_uniform_location(g_program, "u_chroma_key_samples[2]");
        g_uniforms.chroma_key_sample_radii[0] = g_gl.get_uniform_location(g_program, "u_chroma_key_sample_radii[0]");
        g_uniforms.chroma_key_sample_radii[1] = g_gl.get_uniform_location(g_program, "u_chroma_key_sample_radii[1]");
        g_uniforms.chroma_key_sample_radii[2] = g_gl.get_uniform_location(g_program, "u_chroma_key_sample_radii[2]");
        g_uniforms.chroma_key_sample_count = g_gl.get_uniform_location(g_program, "u_chroma_key_sample_count");
        g_uniforms.chroma_key_threshold = g_gl.get_uniform_location(g_program, "u_chroma_key_threshold");
        g_uniforms.chroma_key_softness = g_gl.get_uniform_location(g_program, "u_chroma_key_softness");
        g_uniforms.key_mask = g_gl.get_uniform_location(g_program, "u_key_mask");
        g_uniforms.key_mask_texel_size = g_gl.get_uniform_location(g_program, "u_key_mask_texel_size");
        g_uniforms.edge_connected = g_gl.get_uniform_location(g_program, "u_edge_connected");
        g_uniforms.spill_suppression = g_gl.get_uniform_location(g_program, "u_spill_suppression");
        g_uniforms.matte_preview = g_gl.get_uniform_location(g_program, "u_matte_preview");

        const GLuint mask_vertex = compile_shader(GL_VERTEX_SHADER, kVertexShader);
        const GLuint mask_fragment = mask_vertex
            ? compile_shader(GL_FRAGMENT_SHADER, kKeyMaskFragmentShader) : 0;
        if (mask_vertex && mask_fragment)
        {

            g_mask_program = g_gl.create_program();

            if (g_mask_program)
            {

                g_gl.attach_shader(g_mask_program, mask_vertex);
                g_gl.attach_shader(g_mask_program, mask_fragment);
                g_gl.link_program(g_mask_program);
            }
        }

        if (mask_vertex) g_gl.delete_shader(mask_vertex);
        if (mask_fragment) g_gl.delete_shader(mask_fragment);

        GLint mask_linked = 0;
        if (g_mask_program) g_gl.get_program_iv(g_mask_program, GL_LINK_STATUS, &mask_linked);
        
        if (g_mask_program && mask_linked)
        {

            g_mask_uniforms.source = g_gl.get_uniform_location(g_mask_program, "u_source");
            g_mask_uniforms.mask_input = g_gl.get_uniform_location(g_mask_program, "u_mask_input");
            g_mask_uniforms.mask_size = g_gl.get_uniform_location(g_mask_program, "u_mask_size");
            g_mask_uniforms.source_size = g_gl.get_uniform_location(g_mask_program, "u_source_size");
            g_mask_uniforms.source_aspect = g_gl.get_uniform_location(g_mask_program, "u_source_aspect");
            g_mask_uniforms.key_color = g_gl.get_uniform_location(g_mask_program, "u_key_color");
            g_mask_uniforms.key_samples[0] = g_gl.get_uniform_location(g_mask_program, "u_key_samples[0]");
            g_mask_uniforms.key_samples[1] = g_gl.get_uniform_location(g_mask_program, "u_key_samples[1]");
            g_mask_uniforms.key_samples[2] = g_gl.get_uniform_location(g_mask_program, "u_key_samples[2]");
            g_mask_uniforms.key_sample_radii[0] = g_gl.get_uniform_location(g_mask_program, "u_key_sample_radii[0]");
            g_mask_uniforms.key_sample_radii[1] = g_gl.get_uniform_location(g_mask_program, "u_key_sample_radii[1]");
            g_mask_uniforms.key_sample_radii[2] = g_gl.get_uniform_location(g_mask_program, "u_key_sample_radii[2]");
            g_mask_uniforms.key_sample_count = g_gl.get_uniform_location(g_mask_program, "u_key_sample_count");
            g_mask_uniforms.threshold = g_gl.get_uniform_location(g_mask_program, "u_threshold");
            g_mask_uniforms.softness = g_gl.get_uniform_location(g_mask_program, "u_softness");
            g_mask_uniforms.stereo = g_gl.get_uniform_location(g_mask_program, "u_stereo");
            g_mask_uniforms.projection = g_gl.get_uniform_location(g_mask_program, "u_projection");
            g_mask_uniforms.seed_pass = g_gl.get_uniform_location(g_mask_program, "u_seed_pass");
        }
        else
        {

            if (g_mask_program) g_gl.delete_program(g_mask_program);
            g_mask_program = 0;

            app_log("vr", "Edge-connected chroma mask unavailable; using color-only keying.");
        }

        g_gl.gen_vertex_arrays(1, &g_vao);

        if (!g_vao)
        {

            set_error("Could not create the VR preview vertex array.");

            g_gl.delete_program(g_program);
            g_program = 0;
            g_failed = true;

            app_log("vr", "Desktop preview setup failed: %s", g_error.c_str());
            return false;
        }

        g_initialized = true;

        app_log("vr", "Desktop projection preview initialized (OpenGL 3.0 shader pipeline)");

        return true;
    }

    bool ensure_output_target(int width, int height)
    {

        if (width <= 0 || height <= 0)
        {

            return false;
        }
        if (g_output_texture && g_output_width == width && g_output_height == height)
        {

            return true;
        }

        GLint previous_read_framebuffer = 0;
        GLint previous_draw_framebuffer = 0;
        GLint previous_texture = 0;

        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);

        if (g_output_framebuffer) g_gl.delete_framebuffers(1, &g_output_framebuffer);
        if (g_output_texture) glDeleteTextures(1, &g_output_texture);

        g_output_framebuffer = 0;
        g_output_texture = 0;

        glGenTextures(1, &g_output_texture);
        glBindTexture(GL_TEXTURE_2D, g_output_texture);

        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        g_gl.gen_framebuffers(1, &g_output_framebuffer);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_output_framebuffer);
        g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                    GL_TEXTURE_2D, g_output_texture, 0);
        const GLenum framebuffer_status = g_gl.check_framebuffer_status(GL_FRAMEBUFFER);

        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));

        if (framebuffer_status != GL_FRAMEBUFFER_COMPLETE)
        {

            set_error("Could not create the desktop VR preview framebuffer.");
            if (g_output_framebuffer) g_gl.delete_framebuffers(1, &g_output_framebuffer);
            if (g_output_texture) glDeleteTextures(1, &g_output_texture);

            g_output_framebuffer = 0;
            g_output_texture = 0;
            g_output_width = 0;
            g_output_height = 0;

            app_log("vr", "Desktop preview framebuffer failed: %s", g_error.c_str());

            return false;
        }

        g_output_width = width;
        g_output_height = height;

        return true;
    }

    void report_stats(int source_width, int source_height, double elapsed_ms)
    {

        const auto now = std::chrono::steady_clock::now();
        if (g_stats_start.time_since_epoch().count() == 0)
        {

            g_stats_start = now;
        }

        ++g_render_calls;
        g_render_total_ms += elapsed_ms;
        g_render_max_ms = std::max(g_render_max_ms, elapsed_ms);

        if (now - g_stats_start >= std::chrono::seconds(5))
        {

            app_log("vr", "preview submit stats: calls=%llu source=%dx%d output=%dx%d cpu_avg=%.3fms cpu_max=%.3fms",
                    g_render_calls, source_width, source_height, g_output_width, g_output_height,
                    g_render_calls ? g_render_total_ms / g_render_calls : 0.0, g_render_max_ms);
            g_render_calls = 0;
            g_render_total_ms = 0.0;
            g_render_max_ms = 0.0;
            g_stats_start = now;
        }
    }

    float source_aspect_for(const VideoFormat& format, int width, int height)
    {

        if (format.aspect == VrAspect::StandardHD) return 16.0f / 9.0f;
        if (format.aspect == VrAspect::Wide) return 21.0f / 9.0f;

        if (width <= 0 || height <= 0) return 1.0f;

        const float frame_aspect = static_cast<float>(width) / static_cast<float>(height);

        if (format.stereo == VrStereo::SideBySide)
        {

            return frame_aspect >= 3.0f ? frame_aspect * 0.5f : frame_aspect;
        }
        if (format.stereo == VrStereo::TopBottom) return frame_aspect * 2.0f;

        return frame_aspect;
    }

    int projection_value(VrProjection projection)
    {

        switch (projection)
        {

            case VrProjection::Perspective: return 0;
            case VrProjection::Fisheye: return 1;
            case VrProjection::Equirectangular: return 2;
            case VrProjection::Cubemap: return 3;
        }

        return 0;
    }

    int stereo_value(VrStereo stereo)
    {

        switch (stereo)
        {

            case VrStereo::Mono: return 0;
            case VrStereo::SideBySide: return 1;
            case VrStereo::TopBottom: return 2;
        }

        return 0;
    }

    bool key_settings_match(const VrChromaKeySettings& a, const VrChromaKeySettings& b)
    {

        return std::fabs(a.key_color[0] - b.key_color[0]) < 0.0005f &&
            std::fabs(a.key_color[1] - b.key_color[1]) < 0.0005f &&
            std::fabs(a.key_color[2] - b.key_color[2]) < 0.0005f &&
            std::fabs(a.threshold - b.threshold) < 0.0005f &&
            std::fabs(a.softness - b.softness) < 0.0005f &&
            a.sampled_color_count == b.sampled_color_count &&
            std::fabs(a.sampled_colors[0][0] - b.sampled_colors[0][0]) < 0.0005f &&
            std::fabs(a.sampled_colors[0][1] - b.sampled_colors[0][1]) < 0.0005f &&
            std::fabs(a.sampled_colors[0][2] - b.sampled_colors[0][2]) < 0.0005f &&
            std::fabs(a.sampled_colors[1][0] - b.sampled_colors[1][0]) < 0.0005f &&
            std::fabs(a.sampled_colors[1][1] - b.sampled_colors[1][1]) < 0.0005f &&
            std::fabs(a.sampled_colors[1][2] - b.sampled_colors[1][2]) < 0.0005f &&
            std::fabs(a.sampled_colors[2][0] - b.sampled_colors[2][0]) < 0.0005f &&
            std::fabs(a.sampled_colors[2][1] - b.sampled_colors[2][1]) < 0.0005f &&
            std::fabs(a.sampled_colors[2][2] - b.sampled_colors[2][2]) < 0.0005f &&
            std::fabs(a.sampled_color_radii[0] - b.sampled_color_radii[0]) < 0.0005f &&
            std::fabs(a.sampled_color_radii[1] - b.sampled_color_radii[1]) < 0.0005f &&
            std::fabs(a.sampled_color_radii[2] - b.sampled_color_radii[2]) < 0.0005f &&
            a.edge_connected == b.edge_connected;
    }

    bool ensure_key_mask_target(int width, int height)
    {

        if (width <= 0 || height <= 0) return false;
        if (g_key_mask_textures[0] && g_key_mask_textures[1] &&
            g_key_mask_framebuffers[0] && g_key_mask_framebuffers[1] &&
            g_key_mask_width == width && g_key_mask_height == height)
        {

            return true;
        }

        GLint previous_read_framebuffer = 0;
        GLint previous_draw_framebuffer = 0;
        GLint previous_active_texture = 0;
        GLint previous_texture = 0;

        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);

        g_gl.active_texture(GL_TEXTURE0);

        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);

        if (g_key_mask_framebuffers[0]) g_gl.delete_framebuffers(2, g_key_mask_framebuffers);
        if (g_key_mask_textures[0]) glDeleteTextures(2, g_key_mask_textures);

        g_key_mask_framebuffers[0] = g_key_mask_framebuffers[1] = 0;
        g_key_mask_textures[0] = g_key_mask_textures[1] = 0;
        g_key_mask_width = g_key_mask_height = 0;

        glGenTextures(2, g_key_mask_textures);

        g_gl.gen_framebuffers(2, g_key_mask_framebuffers);
        bool complete = g_key_mask_textures[0] && g_key_mask_textures[1] &&
                        g_key_mask_framebuffers[0] && g_key_mask_framebuffers[1];
        for (int i = 0; i < 2 && complete; ++i)
        {

            glBindTexture(GL_TEXTURE_2D, g_key_mask_textures[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                        GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_key_mask_framebuffers[i]);
            g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                        GL_TEXTURE_2D, g_key_mask_textures[i], 0);
            complete = g_gl.check_framebuffer_status(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }

        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));

        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
        g_gl.active_texture(static_cast<GLenum>(previous_active_texture));

        if (!complete)
        {

            if (g_key_mask_framebuffers[0]) g_gl.delete_framebuffers(2, g_key_mask_framebuffers);
            if (g_key_mask_textures[0]) glDeleteTextures(2, g_key_mask_textures);

            g_key_mask_framebuffers[0] = g_key_mask_framebuffers[1] = 0;
            g_key_mask_textures[0] = g_key_mask_textures[1] = 0;

            return false;
        }

        g_key_mask_width = width;
        g_key_mask_height = height;
        g_key_mask_ready = false;

        return true;
    }

    bool render_edge_connected_mask(GLuint source_texture, int source_width, int source_height,
                                    const VideoFormat& format)
    {

        if (!g_mask_program || !g_chroma_key_settings.edge_connected ||
            !source_texture || source_width <= 0 || source_height <= 0)
        {

            return false;
        }

        const auto now = std::chrono::steady_clock::now();

        if (g_key_mask_ready && source_texture == g_last_mask_source_texture &&
            now - g_last_mask_update < std::chrono::milliseconds(5) &&
            key_settings_match(g_chroma_key_settings, g_last_mask_settings))
        {

            return true;
        }

        const float scale = 256.0f / static_cast<float>(std::max(source_width, source_height));
        const int mask_width = std::clamp(static_cast<int>(std::lround(source_width * scale)), 96, 256);
        const int mask_height = std::clamp(static_cast<int>(std::lround(source_height * scale)), 64, 256);

        if (!ensure_key_mask_target(mask_width, mask_height)) return false;

        GLint previous_read_framebuffer = 0;
        GLint previous_draw_framebuffer = 0;
        GLint previous_viewport[4] = {};
        GLint previous_program = 0;
        GLint previous_active_texture = 0;
        GLint previous_texture0 = 0;
        GLint previous_vao = 0;

        GLboolean previous_color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};

        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
        glGetIntegerv(GL_VIEWPORT, previous_viewport);
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vao);
        glGetBooleanv(GL_COLOR_WRITEMASK, previous_color_mask);

        g_gl.active_texture(GL_TEXTURE0);

        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture0);

        const GLboolean blend_was_enabled = glIsEnabled(GL_BLEND);
        const GLboolean depth_was_enabled = glIsEnabled(GL_DEPTH_TEST);
        const GLboolean cull_was_enabled = glIsEnabled(GL_CULL_FACE);
        const GLboolean scissor_was_enabled = glIsEnabled(GL_SCISSOR_TEST);

        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        g_gl.use_program(g_mask_program);
        g_gl.bind_vertex_array(g_vao);
        g_gl.uniform_2f(g_mask_uniforms.mask_size, static_cast<float>(mask_width),
                        static_cast<float>(mask_height));
        g_gl.uniform_2f(g_mask_uniforms.source_size, static_cast<float>(source_width),
                        static_cast<float>(source_height));
        g_gl.uniform_1f(g_mask_uniforms.source_aspect,
                        source_aspect_for(format, source_width, source_height));
        g_gl.uniform_3f(g_mask_uniforms.key_color,
                        g_chroma_key_settings.key_color[0],
                        g_chroma_key_settings.key_color[1],
                        g_chroma_key_settings.key_color[2]);
        g_gl.uniform_1i(g_mask_uniforms.key_sample_count, g_chroma_key_settings.sampled_color_count);
        for (int sample = 0; sample < 3; ++sample)
        {
            const float* color = g_chroma_key_settings.sampled_color_count > sample
                ? g_chroma_key_settings.sampled_colors[sample] : g_chroma_key_settings.key_color;
            g_gl.uniform_3f(g_mask_uniforms.key_samples[sample], color[0], color[1], color[2]);
            const float radius = g_chroma_key_settings.sampled_color_count > sample
                ? g_chroma_key_settings.sampled_color_radii[sample] : 0.0f;
            g_gl.uniform_1f(g_mask_uniforms.key_sample_radii[sample], radius);
        }
        g_gl.uniform_1f(g_mask_uniforms.threshold, g_chroma_key_settings.threshold);
        g_gl.uniform_1f(g_mask_uniforms.softness, g_chroma_key_settings.softness);
        g_gl.uniform_1i(g_mask_uniforms.stereo, stereo_value(format.stereo));
        g_gl.uniform_1i(g_mask_uniforms.projection, projection_value(format.projection));
        g_gl.uniform_1i(g_mask_uniforms.seed_pass, 1);
        g_gl.uniform_1i(g_mask_uniforms.source, 0);
        g_gl.uniform_1i(g_mask_uniforms.mask_input, 0);

        glViewport(0, 0, mask_width, mask_height);
        g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_key_mask_framebuffers[0]);
        glBindTexture(GL_TEXTURE_2D, source_texture);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        int current = 0;
        g_gl.uniform_1i(g_mask_uniforms.seed_pass, 0);
        
        for (int iteration = 0; iteration < 64; ++iteration)
        {
            
            const int next = 1 - current;
            g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_key_mask_framebuffers[next]);
            glBindTexture(GL_TEXTURE_2D, g_key_mask_textures[current]);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            current = next;
        }

        g_key_mask_texture_index = current;
        g_last_mask_source_texture = source_texture;
        g_last_mask_update = now;
        g_last_mask_settings = g_chroma_key_settings;
        g_key_mask_ready = true;

        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture0));
        g_gl.bind_vertex_array(static_cast<GLuint>(previous_vao));
        g_gl.use_program(static_cast<GLuint>(previous_program));
        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
        glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
        glColorMask(previous_color_mask[0], previous_color_mask[1],
                    previous_color_mask[2], previous_color_mask[3]);
        g_gl.active_texture(static_cast<GLenum>(previous_active_texture));
        if (blend_was_enabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (depth_was_enabled) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        if (cull_was_enabled) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        if (scissor_was_enabled) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        return true;
    }


    void rotate_vector_by_quaternion(const float q[4], const float v[3], float out[3])
    {

        const float qv[3] = {q[0], q[1], q[2]};
        const float cross_a[3] = {
            qv[1] * v[2] - qv[2] * v[1],
            qv[2] * v[0] - qv[0] * v[2],
            qv[0] * v[1] - qv[1] * v[0]
        };
        const float t[3] = {2.0f * cross_a[0], 2.0f * cross_a[1], 2.0f * cross_a[2]};
        const float cross_b[3] = {
            qv[1] * t[2] - qv[2] * t[1],
            qv[2] * t[0] - qv[0] * t[2],
            qv[0] * t[1] - qv[1] * t[0]
        };
        out[0] = v[0] + q[3] * t[0] + cross_b[0];
        out[1] = v[1] + q[3] * t[1] + cross_b[1];
        out[2] = v[2] + q[3] * t[2] + cross_b[2];
    }

    bool normalize_direction(float v[3])
    {

        const float length_squared = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (!std::isfinite(length_squared) || length_squared < 0.000001f) return false;
        const float inverse_length = 1.0f / std::sqrt(length_squared);
        v[0] *= inverse_length;
        v[1] *= inverse_length;
        v[2] *= inverse_length;
        return true;
    }

    bool controller_ray_to_source_uv(const float ray_origin_world[3],
                                    const float ray_direction_world[3],
                                    const float head_position_world[3],
                                    const float head_orientation_xyzw[4],
                                    const float flat_world_orientation_xyzw[4],
                                    bool flat_world_locked,
                                    float yaw_degrees, float pitch_degrees,
                                    float camera_fov_degrees,
                                    float* u_out, float* v_out)
    {

        if (!ray_origin_world || !ray_direction_world || !head_position_world ||
            !head_orientation_xyzw || !flat_world_orientation_xyzw || !u_out || !v_out ||
            g_last_source_width < 8 || g_last_source_height < 8)
            return false;

        float ray[3] = {ray_direction_world[0], ray_direction_world[1], ray_direction_world[2]};
        if (!normalize_direction(ray)) return false;

        const bool flat_screen = flat_world_locked &&
            g_last_source_format.projection == VrProjection::Perspective;
        const float zoom_scale = std::tan(std::clamp(camera_fov_degrees, 35.0f, 120.0f) * kPi / 360.0f) /
                                std::tan(kPi * 0.25f);
        if (!std::isfinite(zoom_scale) || zoom_scale <= 0.0001f) return false;

        if (flat_screen)
        {

            const float inverse_screen[4] = {
                -flat_world_orientation_xyzw[0], -flat_world_orientation_xyzw[1],
                -flat_world_orientation_xyzw[2], flat_world_orientation_xyzw[3]
            };
            float screen_ray[3] = {};
            rotate_vector_by_quaternion(inverse_screen, ray, screen_ray);
            if (screen_ray[2] >= -0.00001f) return false;
            const float inverse_depth = 1.0f / -screen_ray[2];
            const float aspect = std::max(source_aspect_for(g_last_source_format,
                                                            g_last_source_width,
                                                            g_last_source_height), 0.01f);
            const float screen_x = screen_ray[0] * inverse_depth * zoom_scale;
            const float screen_y = screen_ray[1] * inverse_depth * zoom_scale;
            *u_out = 0.5f + screen_x / aspect;
            *v_out = 0.5f - screen_y;
        }
        else
        {

            const float pitch = pitch_degrees * kPi / 180.0f;
            const float yaw = yaw_degrees * kPi / 180.0f;
            const float cp = std::cos(pitch);
            const float sp = std::sin(pitch);
            const float cy = std::cos(yaw);
            const float sy = std::sin(yaw);
            const float undo_pitch[3] = {
                ray[0], cp * ray[1] + sp * ray[2], -sp * ray[1] + cp * ray[2]
            };
            const float undo_yaw[3] = {
                cy * undo_pitch[0] - sy * undo_pitch[2],
                undo_pitch[1],
                sy * undo_pitch[0] + cy * undo_pitch[2]
            };
            const float inverse_head[4] = {
                -head_orientation_xyzw[0], -head_orientation_xyzw[1],
                -head_orientation_xyzw[2], head_orientation_xyzw[3]
            };
            float view_ray[3] = {};
            rotate_vector_by_quaternion(inverse_head, undo_yaw, view_ray);
            if (!normalize_direction(view_ray)) return false;

            const float aspect = std::max(source_aspect_for(g_last_source_format,
                                                            g_last_source_width,
                                                            g_last_source_height), 0.01f);
            if (g_last_source_format.projection == VrProjection::Perspective)
            {

                float origin_from_head[3] = {
                    ray_origin_world[0] - head_position_world[0],
                    ray_origin_world[1] - head_position_world[1],
                    ray_origin_world[2] - head_position_world[2]
                };
                float origin_after_pitch[3] = {
                    origin_from_head[0],
                    cp * origin_from_head[1] + sp * origin_from_head[2],
                    -sp * origin_from_head[1] + cp * origin_from_head[2]
                };
                float origin_after_yaw[3] = {
                    cy * origin_after_pitch[0] - sy * origin_after_pitch[2],
                    origin_after_pitch[1],
                    sy * origin_after_pitch[0] + cy * origin_after_pitch[2]
                };
                float view_origin[3] = {};
                rotate_vector_by_quaternion(inverse_head, origin_after_yaw, view_origin);

                if (view_ray[2] >= -0.00001f) return false;
                const float distance_to_plane = (-1.0f - view_origin[2]) / view_ray[2];
                if (!std::isfinite(distance_to_plane) || distance_to_plane <= 0.0f) return false;
                const float hit_x = view_origin[0] + view_ray[0] * distance_to_plane;
                const float hit_y = view_origin[1] + view_ray[1] * distance_to_plane;
                *u_out = 0.5f + (hit_x * zoom_scale) / aspect;
                *v_out = 0.5f - (hit_y * zoom_scale);
            }
            else
            {

                if (view_ray[2] >= -0.00001f) return false;

                view_ray[0] *= zoom_scale;
                view_ray[1] *= zoom_scale;
                if (!normalize_direction(view_ray)) return false;

                switch (g_last_source_format.projection)
                {

                    case VrProjection::Fisheye:
                    {

                        int content_fov = g_last_source_format.fov_degrees;
                        if (content_fov <= 0) content_fov = 180;

                        float fisheye_ray[3] = {ray[0], ray[1], ray[2]};

                        const float yawed_x = cy * fisheye_ray[0] + sy * fisheye_ray[2];
                        const float yawed_z = -sy * fisheye_ray[0] + cy * fisheye_ray[2];

                        fisheye_ray[0] = yawed_x;
                        fisheye_ray[2] = yawed_z;

                        const float pitched_y = cp * fisheye_ray[1] - sp * fisheye_ray[2];
                        const float pitched_z = sp * fisheye_ray[1] + cp * fisheye_ray[2];

                        fisheye_ray[1] = pitched_y;
                        fisheye_ray[2] = pitched_z;

                        const float theta = std::acos(std::clamp(-fisheye_ray[2], -1.0f, 1.0f)) * zoom_scale;
                        const float half_fov = std::max(content_fov, 1) * kPi / 360.0f;
                        const float xy_length = std::sqrt(
                            fisheye_ray[0] * fisheye_ray[0] + fisheye_ray[1] * fisheye_ray[1]);
                        if (theta > half_fov || theta > kPi || xy_length < 0.000001f)
                        {

                            if (theta < 0.000001f)
                            {

                                *u_out = 0.5f;
                                *v_out = 0.5f;

                                break;
                            }

                            return false;
                        }

                        const float radial = theta / half_fov * 0.5f;
                        const float x_scale = std::min(1.0f, 1.0f / aspect);
                        const float y_scale = std::min(1.0f, aspect);

                        *u_out = 0.5f + (fisheye_ray[0] / xy_length) * radial * x_scale;
                        *v_out = 0.5f - (fisheye_ray[1] / xy_length) * radial * y_scale;

                        break;
                    }
                    case VrProjection::Equirectangular:
                    {

                        int content_fov = g_last_source_format.fov_degrees;
                        if (content_fov <= 0) content_fov = 180;

                        float panorama_ray[3] = {ray[0], ray[1], ray[2]};

                        const float yawed_x = cy * panorama_ray[0] + sy * panorama_ray[2];
                        const float yawed_z = -sy * panorama_ray[0] + cy * panorama_ray[2];

                        panorama_ray[0] = yawed_x;
                        panorama_ray[2] = yawed_z;

                        const float pitched_y = cp * panorama_ray[1] - sp * panorama_ray[2];
                        const float pitched_z = sp * panorama_ray[1] + cp * panorama_ray[2];

                        panorama_ray[1] = pitched_y;
                        panorama_ray[2] = pitched_z;

                        const float radial_length = std::sqrt(
                            panorama_ray[0] * panorama_ray[0] + panorama_ray[1] * panorama_ray[1]);
                        const float polar_angle = std::acos(std::clamp(-panorama_ray[2], -1.0f, 1.0f));
                        const float zoomed_polar_angle = 2.0f * std::atan(
                            std::tan(polar_angle * 0.5f) * zoom_scale);
                        if (radial_length >= 0.000001f)
                        {

                            const float radial_scale = std::sin(zoomed_polar_angle) / radial_length;

                            panorama_ray[0] *= radial_scale;
                            panorama_ray[1] *= radial_scale;
                            panorama_ray[2] = -std::cos(zoomed_polar_angle);
                        }
                        else
                        {

                            panorama_ray[0] = 0.0f;
                            panorama_ray[1] = 0.0f;
                            panorama_ray[2] = panorama_ray[2] < 0.0f ? -1.0f : 1.0f;
                        }

                        const float longitude = std::atan2(panorama_ray[0], -panorama_ray[2]);
                        const float latitude = std::asin(std::clamp(panorama_ray[1], -1.0f, 1.0f));
                        const float content_fov_radians = std::clamp(content_fov, 1, 360) * kPi / 180.0f;

                        if (std::fabs(longitude) > content_fov_radians * 0.5f) return false;

                        *u_out = longitude / content_fov_radians + 0.5f;
                        *v_out = 0.5f - latitude / kPi;

                        break;
                    }
                    case VrProjection::Cubemap:
                    {

                        const float ax = std::fabs(view_ray[0]);
                        const float ay = std::fabs(view_ray[1]);
                        const float az = std::fabs(view_ray[2]);

                        float face = 0.0f;
                        float face_u = 0.5f;
                        float face_v = 0.5f;
                        
                        if (ax >= ay && ax >= az)
                        {

                            if (view_ray[0] >= 0.0f)
                            {

                                face = 0.0f;
                                face_u = -view_ray[2] / ax * 0.5f + 0.5f;
                                face_v = view_ray[1] / ax * 0.5f + 0.5f;
                            }
                            else
                            {

                                face = 1.0f;
                                face_u = view_ray[2] / ax * 0.5f + 0.5f;
                                face_v = view_ray[1] / ax * 0.5f + 0.5f;
                            }
                        }
                        else if (ay >= ax && ay >= az)
                        {

                            if (view_ray[1] >= 0.0f)
                            {

                                face = 2.0f;
                                face_u = view_ray[0] / ay * 0.5f + 0.5f;
                                face_v = -view_ray[2] / ay * 0.5f + 0.5f;
                            }
                            else
                            {

                                face = 3.0f;
                                face_u = view_ray[0] / ay * 0.5f + 0.5f;
                                face_v = view_ray[2] / ay * 0.5f + 0.5f;
                            }
                        }
                        else if (view_ray[2] >= 0.0f)
                        {

                            face = 4.0f;
                            face_u = view_ray[0] / az * 0.5f + 0.5f;
                            face_v = view_ray[1] / az * 0.5f + 0.5f;
                        }
                        else
                        {

                            face = 5.0f;
                            face_u = -view_ray[0] / az * 0.5f + 0.5f;
                            face_v = view_ray[1] / az * 0.5f + 0.5f;
                        }
                        *u_out = (std::fmod(face, 3.0f) + face_u) / 3.0f;
                        *v_out = (std::floor(face / 3.0f) + face_v) / 2.0f;

                        break;
                    }
                    case VrProjection::Perspective:
                        return false;
                }
            }
        }

        return std::isfinite(*u_out) && std::isfinite(*v_out) &&
            *u_out >= 0.0f && *u_out <= 1.0f && *v_out >= 0.0f && *v_out <= 1.0f;
    }

}

unsigned int vr_preview_render(unsigned int source_texture,
                               int source_width,
                               int source_height,
                               int output_width,
                               int output_height,
                               const VideoFormat& format,
                               float yaw_degrees,
                               float pitch_degrees,
                               float camera_fov_degrees)
{

    if (!source_texture || source_width <= 0 || source_height <= 0 ||
        output_width <= 0 || output_height <= 0 || !initialize_renderer() ||
        !ensure_output_target(output_width, output_height))
    {

        return 0;
    }

    GLint previous_read_framebuffer = 0;
    GLint previous_draw_framebuffer = 0;
    GLint previous_viewport[4] = {};
    GLint previous_program = 0;
    GLfloat previous_clear_color[4] = {};
    GLint previous_active_texture = GL_TEXTURE0;
    GLint previous_texture = 0;
    GLint previous_vao = 0;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vao);

    g_gl.active_texture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);

    const auto render_start = std::chrono::steady_clock::now();

    const GLboolean blend_was_enabled = glIsEnabled(GL_BLEND);
    const GLboolean depth_was_enabled = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cull_was_enabled = glIsEnabled(GL_CULL_FACE);
    const GLboolean scissor_was_enabled = glIsEnabled(GL_SCISSOR_TEST);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_output_framebuffer);
    glViewport(0, 0, output_width, output_height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    g_gl.use_program(g_program);
    g_gl.bind_vertex_array(g_vao);

    glBindTexture(GL_TEXTURE_2D, source_texture);

    g_gl.uniform_1i(g_uniforms.source, 0);
    g_gl.uniform_1i(g_uniforms.projection, projection_value(format.projection));
    g_gl.uniform_1i(g_uniforms.stereo, stereo_value(format.stereo));
    g_gl.uniform_1f(g_uniforms.stereo_horizontal_offset,
                    static_cast<float>(format.stereo_horizontal_offset));
    g_gl.uniform_1i(g_uniforms.stereo_swap_eyes, format.stereo_swap_eyes ? 1 : 0);
    g_gl.uniform_2f(g_uniforms.source_size, static_cast<float>(source_width), static_cast<float>(source_height));
    g_gl.uniform_1f(g_uniforms.source_aspect, source_aspect_for(format, source_width, source_height));

    int content_fov = format.fov_degrees;
    if (content_fov <= 0 &&
        (format.projection == VrProjection::Fisheye || format.projection == VrProjection::Equirectangular))
    {

        content_fov = 180;
    }

    if (content_fov <= 0) content_fov = 180;

    g_gl.uniform_1f(g_uniforms.content_fov, static_cast<float>(content_fov));
    g_gl.uniform_1f(g_uniforms.yaw, yaw_degrees * kPi / 180.0f);
    g_gl.uniform_1f(g_uniforms.pitch, pitch_degrees * kPi / 180.0f);
    g_gl.uniform_1f(g_uniforms.camera_fov, camera_fov_degrees);
    g_gl.uniform_1f(g_uniforms.eye_view_aspect,
                     (static_cast<float>(output_width) * 0.5f) / static_cast<float>(output_height));
    g_gl.uniform_2f(g_uniforms.output_size, static_cast<float>(output_width), static_cast<float>(output_height));
    g_gl.uniform_1i(g_uniforms.eye_override, -1);
    g_gl.uniform_1i(g_uniforms.xr_view, 0);
    g_gl.uniform_1i(g_uniforms.alpha_blend, 0);
    g_gl.uniform_1i(g_uniforms.sampling_cursor_active, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
    g_gl.bind_vertex_array(static_cast<GLuint>(previous_vao));
    g_gl.use_program(static_cast<GLuint>(previous_program));
    g_gl.active_texture(static_cast<GLenum>(previous_active_texture));
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
    glClearColor(previous_clear_color[0], previous_clear_color[1],
                 previous_clear_color[2], previous_clear_color[3]);

    if (blend_was_enabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (depth_was_enabled) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (cull_was_enabled) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (scissor_was_enabled) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);

    const double elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - render_start).count();
    report_stats(source_width, source_height, elapsed_ms);
    return g_output_texture;
}

bool vr_preview_render_openxr_eye(unsigned int source_texture,
                                  int source_width,
                                  int source_height,
                                  unsigned int target_framebuffer,
                                  int output_width,
                                  int output_height,
                                  int eye_index,
                                  const VideoFormat& format,
                                  float tan_left,
                                  float tan_right,
                                  float tan_down,
                                  float tan_up,
                                  const float orientation_xyzw[4],
                                  const float flat_world_orientation_xyzw[4],
                                  bool flat_world_locked,
                                  bool alpha_blend_enabled,
                                  unsigned int environment_background_texture,
                                  float yaw_degrees,
                                  float pitch_degrees,
                                  float camera_fov_degrees,
                                  bool update_source_history)
{

    if (!source_texture || !target_framebuffer || source_width <= 0 || source_height <= 0 ||
        output_width <= 0 || output_height <= 0 || (eye_index != 0 && eye_index != 1) ||
        !orientation_xyzw || !flat_world_orientation_xyzw || !initialize_renderer())
    {

        return false;
    }

    if (update_source_history)
    {
        g_last_source_texture = source_texture;
        g_last_source_width = source_width;
        g_last_source_height = source_height;
        g_last_source_format = format;
    }

    const bool key_mask_ready = alpha_blend_enabled && g_chroma_key_settings.chroma_key_enabled &&
        g_chroma_key_settings.edge_connected &&
        render_edge_connected_mask(source_texture, source_width, source_height, format);

    GLint previous_read_framebuffer = 0;
    GLint previous_draw_framebuffer = 0;
    GLint previous_viewport[4] = {};
    GLint previous_program = 0;
    GLint previous_active_texture = 0;
    GLint previous_texture0 = 0;
    GLint previous_texture1 = 0;
    GLint previous_texture2 = 0;
    GLint previous_vao = 0;
    GLboolean previous_color_mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    GLfloat previous_clear_color[4] = {};

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);
    glGetBooleanv(GL_COLOR_WRITEMASK, previous_color_mask);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vao);
    g_gl.active_texture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture0);
    g_gl.active_texture(GL_TEXTURE0 + 1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture1);
    g_gl.active_texture(GL_TEXTURE0 + 2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture2);
    g_gl.active_texture(GL_TEXTURE0);

    const GLboolean blend_was_enabled = glIsEnabled(GL_BLEND);
    const GLboolean depth_was_enabled = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cull_was_enabled = glIsEnabled(GL_CULL_FACE);
    const GLboolean scissor_was_enabled = glIsEnabled(GL_SCISSOR_TEST);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, target_framebuffer);
    glViewport(0, 0, output_width, output_height);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, alpha_blend_enabled ? 0.0f : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    g_gl.use_program(g_program);
    g_gl.bind_vertex_array(g_vao);
    glBindTexture(GL_TEXTURE_2D, source_texture);
    g_gl.active_texture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, key_mask_ready ? g_key_mask_textures[g_key_mask_texture_index] : 0);
    g_gl.active_texture(GL_TEXTURE0 + 2);
    glBindTexture(GL_TEXTURE_2D, environment_background_texture);
    g_gl.active_texture(GL_TEXTURE0);
    g_gl.uniform_1i(g_uniforms.source, 0);
    g_gl.uniform_1i(g_uniforms.key_mask, 1);
    g_gl.uniform_2f(g_uniforms.key_mask_texel_size,
                    key_mask_ready ? 1.0f / static_cast<float>(g_key_mask_width) : 1.0f,
                    key_mask_ready ? 1.0f / static_cast<float>(g_key_mask_height) : 1.0f);
    g_gl.uniform_1i(g_uniforms.projection, projection_value(format.projection));
    g_gl.uniform_1i(g_uniforms.stereo, stereo_value(format.stereo));
    g_gl.uniform_1f(g_uniforms.stereo_horizontal_offset,
                    static_cast<float>(format.stereo_horizontal_offset));
    g_gl.uniform_1i(g_uniforms.stereo_swap_eyes, format.stereo_swap_eyes ? 1 : 0);
    g_gl.uniform_2f(g_uniforms.source_size, static_cast<float>(source_width), static_cast<float>(source_height));
    g_gl.uniform_1f(g_uniforms.source_aspect, source_aspect_for(format, source_width, source_height));

    int content_fov = format.fov_degrees;
    if (content_fov <= 0 &&
        (format.projection == VrProjection::Fisheye || format.projection == VrProjection::Equirectangular))
    {

        content_fov = 180;
    }
    if (content_fov <= 0) content_fov = 180;

    g_gl.uniform_1f(g_uniforms.content_fov, static_cast<float>(content_fov));
    g_gl.uniform_1f(g_uniforms.yaw, yaw_degrees * kPi / 180.0f);
    g_gl.uniform_1f(g_uniforms.pitch, pitch_degrees * kPi / 180.0f);
    g_gl.uniform_1f(g_uniforms.camera_fov, camera_fov_degrees);
    g_gl.uniform_1f(g_uniforms.eye_view_aspect,
                     static_cast<float>(output_width) / static_cast<float>(output_height));
    g_gl.uniform_2f(g_uniforms.output_size, static_cast<float>(output_width), static_cast<float>(output_height));
    g_gl.uniform_1i(g_uniforms.eye_override, eye_index);
    g_gl.uniform_1i(g_uniforms.xr_view, 1);
    g_gl.uniform_4f(g_uniforms.xr_frustum, tan_left, tan_right, tan_down, tan_up);
    g_gl.uniform_4f(g_uniforms.view_orientation,
                    orientation_xyzw[0], orientation_xyzw[1],
                    orientation_xyzw[2], orientation_xyzw[3]);
    g_gl.uniform_4f(g_uniforms.flat_world_orientation,
                    flat_world_orientation_xyzw[0], flat_world_orientation_xyzw[1],
                    flat_world_orientation_xyzw[2], flat_world_orientation_xyzw[3]);
    g_gl.uniform_1i(g_uniforms.flat_world_locked, flat_world_locked ? 1 : 0);
    g_gl.uniform_1i(g_uniforms.alpha_blend, alpha_blend_enabled ? 1 : 0);
    g_gl.uniform_1i(g_uniforms.environment_background, 2);
    g_gl.uniform_1i(g_uniforms.environment_background_enabled,
                    environment_background_texture != 0 ? 1 : 0);
    g_gl.uniform_1i(g_uniforms.chroma_key_enabled,
                    alpha_blend_enabled && g_chroma_key_settings.chroma_key_enabled ? 1 : 0);
    g_gl.uniform_2f(g_uniforms.sampling_cursor_uv,
                    g_color_sampling_cursor_uv[0], g_color_sampling_cursor_uv[1]);
    g_gl.uniform_1i(g_uniforms.sampling_cursor_active,
                    g_color_sampling_cursor_active ? 1 : 0);
    g_gl.uniform_3f(g_uniforms.chroma_key_color,
                    g_chroma_key_settings.key_color[0],
                    g_chroma_key_settings.key_color[1],
                    g_chroma_key_settings.key_color[2]);
    g_gl.uniform_1i(g_uniforms.chroma_key_sample_count, g_chroma_key_settings.sampled_color_count);

    for (int sample = 0; sample < 3; ++sample)
    {

        const float* color = g_chroma_key_settings.sampled_color_count > sample
            ? g_chroma_key_settings.sampled_colors[sample] : g_chroma_key_settings.key_color;
        g_gl.uniform_3f(g_uniforms.chroma_key_samples[sample], color[0], color[1], color[2]);
        const float radius = g_chroma_key_settings.sampled_color_count > sample
            ? g_chroma_key_settings.sampled_color_radii[sample] : 0.0f;
        g_gl.uniform_1f(g_uniforms.chroma_key_sample_radii[sample], radius);
    }
    g_gl.uniform_1f(g_uniforms.chroma_key_threshold, g_chroma_key_settings.threshold);
    g_gl.uniform_1f(g_uniforms.chroma_key_softness, g_chroma_key_settings.softness);
    g_gl.uniform_1i(g_uniforms.edge_connected, key_mask_ready ? 1 : 0);
    g_gl.uniform_1f(g_uniforms.spill_suppression, g_chroma_key_settings.spill_suppression);
    g_gl.uniform_1i(g_uniforms.matte_preview, g_chroma_key_settings.matte_preview ? 1 : 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture0));
    g_gl.active_texture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture1));
    g_gl.active_texture(GL_TEXTURE0 + 2);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture2));
    g_gl.active_texture(GL_TEXTURE0);
    g_gl.bind_vertex_array(static_cast<GLuint>(previous_vao));
    g_gl.use_program(static_cast<GLuint>(previous_program));
    g_gl.active_texture(static_cast<GLenum>(previous_active_texture));
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
    glClearColor(previous_clear_color[0], previous_clear_color[1],
                 previous_clear_color[2], previous_clear_color[3]);
    glColorMask(previous_color_mask[0], previous_color_mask[1],
                previous_color_mask[2], previous_color_mask[3]);
    if (blend_was_enabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (depth_was_enabled) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (cull_was_enabled) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (scissor_was_enabled) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);

    return true;
}

void vr_preview_set_chroma_key_settings(const VrChromaKeySettings& settings)
{
    for (int i = 0; i < 3; ++i)
    {

        g_chroma_key_settings.key_color[i] = std::clamp(settings.key_color[i], 0.0f, 1.0f);
    }
    
    g_chroma_key_settings.threshold = std::clamp(settings.threshold, 0.0f, 1.0f);
    g_chroma_key_settings.softness = std::clamp(settings.softness, 0.001f, 0.5f);
    g_chroma_key_settings.spill_suppression = std::clamp(settings.spill_suppression, 0.0f, 1.0f);
    g_chroma_key_settings.sampled_color_count = std::clamp(settings.sampled_color_count, 0, 3);
    
    for (int sample = 0; sample < 3; ++sample)
    {

        for (int channel = 0; channel < 3; ++channel)
        {

            g_chroma_key_settings.sampled_colors[sample][channel] =
                std::clamp(settings.sampled_colors[sample][channel], 0.0f, 1.0f);
        }

        g_chroma_key_settings.sampled_color_radii[sample] =
            std::clamp(settings.sampled_color_radii[sample], 0.0f, 0.08f);
    }
    g_chroma_key_settings.chroma_key_enabled = settings.chroma_key_enabled;
    g_chroma_key_settings.edge_connected = settings.edge_connected;
    g_chroma_key_settings.matte_preview = settings.matte_preview;

    if (!key_settings_match(g_chroma_key_settings, g_last_mask_settings))
    {

        g_key_mask_ready = false;
    }
}

bool vr_preview_sample_edge_background_color(float rgb_out[3])
{

    if (!rgb_out || !g_last_source_texture || g_last_source_width < 8 ||
        g_last_source_height < 8 || !initialize_renderer())
    {

        return false;
    }

    GLint previous_read_framebuffer = 0;
    GLint previous_draw_framebuffer = 0;
    GLint previous_pack_alignment = 4;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &previous_pack_alignment);

    if (!g_edge_sample_framebuffer) g_gl.gen_framebuffers(1, &g_edge_sample_framebuffer);
    if (!g_edge_sample_framebuffer) return false;

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_edge_sample_framebuffer);
    g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, g_last_source_texture, 0);
    const bool complete = g_gl.check_framebuffer_status(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (!complete)
    {
        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
        return false;
    }

    const int width = g_last_source_width;
    const int height = g_last_source_height;

    std::vector<float> channels[3];

    auto add_pixel = [&](const unsigned char* pixel)
    {

        for (int channel = 0; channel < 3; ++channel)
        {

            channels[channel].push_back(static_cast<float>(pixel[channel]) / 255.0f);
        }
    };

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if (g_last_source_format.projection == VrProjection::Fisheye)
    {

        const float aspect = source_aspect_for(g_last_source_format, width, height);
        const float x_scale = std::min(1.0f, 1.0f / std::max(aspect, 0.01f));
        const float y_scale = std::min(1.0f, std::max(aspect, 0.01f));
        const int eye_count = g_last_source_format.stereo == VrStereo::Mono ? 1 : 2;

        unsigned char pixel[4] = {};

        for (int eye = 0; eye < eye_count; ++eye)
        {

            for (int point = 0; point < 16; ++point)
            {

                const float angle = (static_cast<float>(point) / 16.0f) * 6.28318530718f;
                const float local_u = 0.5f + std::cos(angle) * 0.49f * x_scale;
                const float local_v = 0.5f + std::sin(angle) * 0.49f * y_scale;

                float u = local_u;
                float v = local_v;

                if (g_last_source_format.stereo == VrStereo::SideBySide)
                    u = (static_cast<float>(eye) + local_u) * 0.5f;
                else if (g_last_source_format.stereo == VrStereo::TopBottom)
                    v = (static_cast<float>(eye) + local_v) * 0.5f;
                const int x = std::clamp(static_cast<int>(std::lround(u * (width - 1))), 0, width - 1);
                const int y = std::clamp(static_cast<int>(std::lround(v * (height - 1))), 0, height - 1);
                glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                add_pixel(pixel);
            }
        }
    }
    else
    {

        std::vector<unsigned char> bottom(static_cast<size_t>(width) * 4u);
        std::vector<unsigned char> top(static_cast<size_t>(width) * 4u);
        std::vector<unsigned char> left(static_cast<size_t>(height) * 4u);
        std::vector<unsigned char> right(static_cast<size_t>(height) * 4u);

        glReadPixels(0, 0, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, bottom.data());
        glReadPixels(0, height - 1, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, top.data());
        glReadPixels(0, 0, 1, height, GL_RGBA, GL_UNSIGNED_BYTE, left.data());
        glReadPixels(width - 1, 0, 1, height, GL_RGBA, GL_UNSIGNED_BYTE, right.data());

        for (int i = 1; i <= 15; ++i)
        {

            const int x = std::clamp((width * i) / 16, 0, width - 1);
            const int y = std::clamp((height * i) / 16, 0, height - 1);

            add_pixel(&bottom[static_cast<size_t>(x) * 4u]);
            add_pixel(&top[static_cast<size_t>(x) * 4u]);
            add_pixel(&left[static_cast<size_t>(y) * 4u]);
            add_pixel(&right[static_cast<size_t>(y) * 4u]);
        }
    }
    const GLenum read_error = glGetError();
    glPixelStorei(GL_PACK_ALIGNMENT, previous_pack_alignment);

    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));

    if (read_error != GL_NO_ERROR) return false;

    for (int channel = 0; channel < 3; ++channel)
    {

        auto& values = channels[channel];
        if (values.empty()) return false;
        const size_t middle = values.size() / 2;
        std::nth_element(values.begin(), values.begin() + middle, values.end());
        rgb_out[channel] = values[middle];
    }
    return true;
}

bool vr_preview_sample_color_region_from_ray(const float ray_origin_world[3],
                                             const float ray_direction_world[3],
                                             const float head_position_world[3],
                                             const float head_orientation_xyzw[4],
                                             const float flat_world_orientation_xyzw[4],
                                             bool flat_world_locked,
                                             float yaw_degrees,
                                             float pitch_degrees,
                                             float camera_fov_degrees,
                                             float rgb_out[3],
                                             float* color_radius_out)
{
    if (!rgb_out || !color_radius_out || !ray_origin_world || !ray_direction_world ||
        !head_position_world || !head_orientation_xyzw || !flat_world_orientation_xyzw || !g_last_source_texture ||
        g_last_source_width < 8 || g_last_source_height < 8 || !initialize_renderer())
        return false;

    float local_u = 0.0f;
    float local_v = 0.0f;
    if (!controller_ray_to_source_uv(ray_origin_world, ray_direction_world, head_position_world,
                                     head_orientation_xyzw, flat_world_orientation_xyzw, flat_world_locked,
                                     yaw_degrees, pitch_degrees, camera_fov_degrees,
                                     &local_u, &local_v))
        return false;

    GLint previous_read_framebuffer = 0;
    GLint previous_draw_framebuffer = 0;
    GLint previous_pack_alignment = 4;

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_framebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_framebuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &previous_pack_alignment);

    if (!g_edge_sample_framebuffer) g_gl.gen_framebuffers(1, &g_edge_sample_framebuffer);
    if (!g_edge_sample_framebuffer) return false;

    g_gl.bind_framebuffer(GL_FRAMEBUFFER, g_edge_sample_framebuffer);
    g_gl.framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, g_last_source_texture, 0);
    const bool complete = g_gl.check_framebuffer_status(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (!complete)
    {

        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
        return false;
    }

    const int width = g_last_source_width;
    const int height = g_last_source_height;
    const int eye_count = g_last_source_format.stereo == VrStereo::Mono ? 1 : 2;
    const int eye_width = g_last_source_format.stereo == VrStereo::SideBySide ? width / 2 : width;
    const int eye_height = g_last_source_format.stereo == VrStereo::TopBottom ? height / 2 : height;

    if (eye_width < 8 || eye_height < 8)
    {

        g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
        g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));

        return false;
    }

    const int radius = std::clamp(static_cast<int>(std::lround(
        static_cast<float>(std::min(eye_width, eye_height)) * 0.0125f)), 6, 24);
    std::vector<float> channels[3];
    std::vector<std::array<float, 3>> sampled_pixels;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    for (int eye = 0; eye < eye_count; ++eye)
    {

        const int eye_x0 = g_last_source_format.stereo == VrStereo::SideBySide ? eye * eye_width : 0;
        const int eye_y0 = g_last_source_format.stereo == VrStereo::TopBottom ? eye * eye_height : 0;
        const int center_x = eye_x0 + std::clamp(
            static_cast<int>(std::lround(local_u * static_cast<float>(eye_width - 1))), 0, eye_width - 1);
        const int center_y = eye_y0 + std::clamp(
            static_cast<int>(std::lround(local_v * static_cast<float>(eye_height - 1))), 0, eye_height - 1);
        const int x0 = std::max(eye_x0, center_x - radius);
        const int y0 = std::max(eye_y0, center_y - radius);
        const int x1 = std::min(eye_x0 + eye_width - 1, center_x + radius);
        const int y1 = std::min(eye_y0 + eye_height - 1, center_y + radius);
        const int patch_width = x1 - x0 + 1;
        const int patch_height = y1 - y0 + 1;
        if (patch_width <= 0 || patch_height <= 0) continue;

        std::vector<unsigned char> pixels(static_cast<size_t>(patch_width) *
                                          static_cast<size_t>(patch_height) * 4u);
        glReadPixels(x0, y0, patch_width, patch_height,
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        const size_t pixel_count = static_cast<size_t>(patch_width) * static_cast<size_t>(patch_height);
        
        for (size_t pixel = 0; pixel < pixel_count; ++pixel)
        {

            std::array<float, 3> color = {};

            for (int channel = 0; channel < 3; ++channel)
            {

                color[static_cast<size_t>(channel)] =
                    static_cast<float>(pixels[pixel * 4u + static_cast<size_t>(channel)]) / 255.0f;
                channels[channel].push_back(color[static_cast<size_t>(channel)]);
            }
            sampled_pixels.push_back(color);
        }
    }

    const GLenum read_error = glGetError();
    glPixelStorei(GL_PACK_ALIGNMENT, previous_pack_alignment);
    g_gl.bind_framebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read_framebuffer));
    g_gl.bind_framebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw_framebuffer));
    if (read_error != GL_NO_ERROR) return false;

    for (int channel = 0; channel < 3; ++channel)
    {

        if (channels[channel].empty()) return false;
        auto& values = channels[channel];
        const size_t middle = values.size() / 2;
        std::nth_element(values.begin(), values.begin() + middle, values.end());
        rgb_out[channel] = values[middle];
    }

    std::vector<float> color_distances;
    color_distances.reserve(sampled_pixels.size());

    for (const auto& pixel : sampled_pixels)
    {

        const float dr = pixel[0] - rgb_out[0];
        const float dg = pixel[1] - rgb_out[1];
        const float db = pixel[2] - rgb_out[2];
        const float luminance = dr * 0.299f + dg * 0.587f + db * 0.114f;
        const float cb = (db - luminance) * 0.564f;
        const float cr = (dr - luminance) * 0.713f;
        const float dy = luminance * 0.65f;
        color_distances.push_back(std::sqrt(dy * dy + (cb * 1.35f) * (cb * 1.35f) +
                                            (cr * 1.35f) * (cr * 1.35f)));
    }

    if (color_distances.empty()) return false;
    const size_t radius_index = std::min(color_distances.size() - 1,
        static_cast<size_t>(std::floor(static_cast<double>(color_distances.size() - 1) * 0.80)));
    std::nth_element(color_distances.begin(), color_distances.begin() + radius_index,
                     color_distances.end());
    *color_radius_out = std::clamp(color_distances[radius_index] + 0.003f, 0.0f, 0.08f);

    return true;
}

bool vr_preview_set_color_sampling_cursor_from_ray(const float ray_origin_world[3],
                                                   const float ray_direction_world[3],
                                                   const float head_position_world[3],
                                                   const float head_orientation_xyzw[4],
                                                   const float flat_world_orientation_xyzw[4],
                                                   bool flat_world_locked,
                                                   float yaw_degrees,
                                                   float pitch_degrees,
                                                   float camera_fov_degrees)
{

    float u = 0.0f;
    float v = 0.0f;

    if (!controller_ray_to_source_uv(ray_origin_world, ray_direction_world, head_position_world,
                                     head_orientation_xyzw, flat_world_orientation_xyzw, flat_world_locked,
                                     yaw_degrees, pitch_degrees, camera_fov_degrees, &u, &v))
    {

        g_color_sampling_cursor_active = false;

        return false;
    }

    g_color_sampling_cursor_uv[0] = u;
    g_color_sampling_cursor_uv[1] = v;
    g_color_sampling_cursor_active = true;

    return true;
}

void vr_preview_clear_color_sampling_cursor(void)
{

    g_color_sampling_cursor_active = false;
}

void vr_preview_shutdown(void)
{

    g_color_sampling_cursor_active = false;

    if (g_output_framebuffer && g_gl.delete_framebuffers)
    {

        g_gl.delete_framebuffers(1, &g_output_framebuffer);
    }

    if (g_key_mask_framebuffers[0] && g_gl.delete_framebuffers)
    {
        g_gl.delete_framebuffers(2, g_key_mask_framebuffers);
    }

    if (g_edge_sample_framebuffer && g_gl.delete_framebuffers)
    {
        g_gl.delete_framebuffers(1, &g_edge_sample_framebuffer);
    }
    
    if (g_key_mask_textures[0]) glDeleteTextures(2, g_key_mask_textures);

    if (g_output_texture)
    {

        glDeleteTextures(1, &g_output_texture);
    }

    if (g_vao && g_gl.delete_vertex_arrays)
    {

        g_gl.delete_vertex_arrays(1, &g_vao);
    }

    if (g_program && g_gl.delete_program)
    {

        g_gl.delete_program(g_program);
    }

    if (g_mask_program && g_gl.delete_program)
    {
        g_gl.delete_program(g_mask_program);
    }

    g_output_framebuffer = 0;
    g_output_texture = 0;
    g_key_mask_framebuffers[0] = g_key_mask_framebuffers[1] = 0;
    g_key_mask_textures[0] = g_key_mask_textures[1] = 0;
    g_edge_sample_framebuffer = 0;
    g_key_mask_width = g_key_mask_height = 0;
    g_key_mask_ready = false;
    g_last_source_texture = 0;
    g_last_source_width = g_last_source_height = 0;
    g_last_mask_source_texture = 0;
    g_last_mask_update = {};
    g_vao = 0;
    g_program = 0;
    g_mask_program = 0;
    g_output_width = 0;
    g_output_height = 0;
    g_initialized = false;
    g_failed = false;
    g_error.clear();
    g_stats_start = {};
    g_render_calls = 0;
    g_render_total_ms = 0.0;
    g_render_max_ms = 0.0;
    g_gl = {};
    g_uniforms = {};
    g_mask_uniforms = {};
}
