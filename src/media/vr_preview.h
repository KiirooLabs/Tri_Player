#ifndef TRI_PLAYER_VR_PREVIEW_H
#define TRI_PLAYER_VR_PREVIEW_H

#include "media/video_format.h"

// Chroma key is applied to every decoded video while OpenXR AR mode is active.
// key_color is RGB in the same normalized [0, 1] range as the sampled video texture.
struct VrChromaKeySettings
{
    float key_color[3] = {0.45f, 0.45f, 0.45f};
    float threshold = 0.08f;
    float softness = 0.06f;
    float spill_suppression = 0.45f;
    // When nonzero, the keyer matches against up to three sampled background tones.
    // key_color remains the manual/fallback color shown by the UI color wheel.
    float sampled_colors[3][3] = {};
    // Per-area color spread captured from the sampled neighborhood, in key-distance units.
    float sampled_color_radii[3] = {};
    int sampled_color_count = 0;
    bool edge_connected = true;
    bool matte_preview = false;
};

// Updates the session-only key settings used by the OpenXR eye renderer.
void vr_preview_set_chroma_key_settings(const VrChromaKeySettings& settings);

// Samples multiple points around the most recently submitted source-frame border and returns
// their per-channel median. Call only on the current OpenGL-context thread (the VR panel thread).
bool vr_preview_sample_edge_background_color(float rgb_out[3]);

// Samples a square neighborhood around the controller's actual aim-ray intersection with the
// currently displayed video. Origins and directions are in OpenXR LOCAL/reference space.
// All calls must run on the current OpenGL-context thread.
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
// Updates a small in-video pointer while the controller background selector is active.
// The pointer uses the controller ray origin and direction for perspective video.
// Returns false when the aim ray is outside the visible video image.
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

// Renders a desktop, side-by-side preview of the selected VR projection. All calls must be made
// on the thread that owns the current OpenGL context. Returns the output texture, or 0 on failure.
unsigned int vr_preview_render(unsigned int source_texture,
                               int source_width,
                               int source_height,
                               int output_width,
                               int output_height,
                               const VideoFormat& format,
                               float yaw_degrees,
                               float pitch_degrees,
                               float camera_fov_degrees);

// Renders one OpenXR eye directly into the currently supplied framebuffer. The quaternion is
// the OpenXR view orientation in x, y, z, w order; the four frustum values are tangent-space
// left, right, down, up. All calls must run on the current GL-context thread.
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
                                  float yaw_degrees,
                                  float pitch_degrees,
                                  float camera_fov_degrees);

void vr_preview_shutdown(void);

#endif
