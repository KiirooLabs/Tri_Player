/*
 * media/vr_preview.h - GPU projection renderer and AR/chroma-key sampling helpers.
 *
 * DESIGN / WHY THIS IS SEPARATE FROM THE OPENXR SESSION
 * ----------------------------------------------------
 * vr_session owns OpenXR runtime/session/swapchain lifecycle; this module owns the
 * OpenGL shader work that maps a decoded source texture into a projection. The same
 * projection logic can render a desktop preview or one OpenXR eye, without making
 * shader math and chroma-key behavior part of the runtime/session controller.
 *
 * VrChromaKeySettings
 *   Session-only AR key configuration: manual RGB key color, threshold, softness,
 *   spill suppression, up to three sampled background colors and their local color
 *   radii, edge-connected masking, and matte-preview mode. RGB values are normalized
 *   to 0..1. The manual key remains the UI's editable/fallback color even when sampled
 *   tones are present.
 *
 * SETTINGS AND COLOR SAMPLING
 * ---------------------------
 * vr_preview_set_chroma_key_settings(settings)
 *   Publishes the current key settings used by the OpenXR eye shader. It does not
 *   persist user settings to disk; the current AR key is session state.
 *
 * vr_preview_sample_edge_background_color(rgb_out)
 *   Samples several points around the most recently submitted source-frame border and
 *   returns a per-channel median. This is a robust estimate for a background color
 *   around the image edge, rather than trusting one possibly noisy pixel.
 *
 * vr_preview_sample_color_region_from_ray(...)
 *   Intersects a controller aim ray with the displayed video projection, maps the
 *   hit to source UV, and samples a neighborhood around that point. It accepts the
 *   head pose, optional locked world orientation, and current yaw/pitch/FOV so sampling
 *   uses the same view transform the user sees. It returns both a representative RGB
 *   and a color-spread radius for the sampled patch.
 *
 * vr_preview_set_color_sampling_cursor_from_ray(...)
 *   Updates the in-video cursor showing where the controller ray lands. Returns false
 *   when the ray misses the visible image. vr_preview_clear_color_sampling_cursor()
 *   removes that cursor when selection ends.
 *
 * RENDERING
 * ---------
 * vr_preview_render(source_texture, source_size, output_size, format, view)
 *   Renders the selected projection as a desktop side-by-side preview and returns the
 *   output GL texture ID, or 0 if rendering fails.
 *
 * vr_preview_render_openxr_eye(...)
 *   Renders one eye into the framebuffer supplied by vr_session. The eye index,
 *   tangent-space frustum, OpenXR view quaternion, format, and optional locked flat
 *   world orientation define the view. Alpha blending controls AR transparency/keying.
 *
 * vr_preview_shutdown() releases shader, framebuffer, and texture resources owned by
 * this renderer. All sampling and rendering calls require the current GL-context thread.
 */
#ifndef TRI_PLAYER_VR_PREVIEW_H
#define TRI_PLAYER_VR_PREVIEW_H

#include "media/video_format.h"

struct VrChromaKeySettings
{
    float key_color[3] = {0.45f, 0.45f, 0.45f};
    float threshold = 0.08f;
    float softness = 0.06f;
    float spill_suppression = 0.45f;
    float sampled_colors[3][3] = {};
    float sampled_color_radii[3] = {};
    int sampled_color_count = 0;
    bool chroma_key_enabled = false;
    bool edge_connected = true;
    bool matte_preview = false;
};

void vr_preview_set_chroma_key_settings(const VrChromaKeySettings& settings);
bool vr_preview_sample_edge_background_color(float rgb_out[3]);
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
                                             float* color_radius_out);

bool vr_preview_set_color_sampling_cursor_from_ray(const float ray_origin_world[3],
                                                   const float ray_direction_world[3],
                                                   const float head_position_world[3],
                                                   const float head_orientation_xyzw[4],
                                                   const float flat_world_orientation_xyzw[4],
                                                   bool flat_world_locked,
                                                   float yaw_degrees,
                                                   float pitch_degrees,
                                                   float camera_fov_degrees);
void vr_preview_clear_color_sampling_cursor(void);
unsigned int vr_preview_render(unsigned int source_texture,
                               int source_width,
                               int source_height,
                               int output_width,
                               int output_height,
                               const VideoFormat& format,
                               float yaw_degrees,
                               float pitch_degrees,
                               float camera_fov_degrees);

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
                                  bool update_source_history = true);

void vr_preview_shutdown(void);

#endif
