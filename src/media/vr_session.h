#ifndef TRI_PLAYER_VR_SESSION_H
#define TRI_PLAYER_VR_SESSION_H

#include "media/video_format.h"

// OpenXR session and stereo presentation. All functions except the status/query helpers must
// be called on the thread that owns the GLFW OpenGL context.
bool vr_session_initialize(void);
void vr_session_shutdown(void);
bool vr_session_is_initialized(void);
bool vr_session_is_running(void);
// AR test mode is available only when the active runtime advertises both alpha and opaque blend modes.
bool vr_session_alpha_blend_available(void);
bool vr_session_alpha_blend_enabled(void);
// Switches the active xrEndFrame environment blend mode. Opaque remains the default/fallback.
bool vr_session_set_alpha_blend_enabled(bool enabled);
// Returns the maximum recommended per-eye swapchain dimensions when OpenXR is initialized.
bool vr_session_get_recommended_eye_size(int* width, int* height);
const char* vr_session_status(void);

// Controller input sampled by OpenXR at the predicted display time of the most recent frame.
// The arrays contain LOCAL-space pose data (quaternion x/y/z/w). Values are zero/false when the
// action is inactive or the pose is not currently tracked.
struct VrControllerInputState
{
    bool aim_pose_valid = false;
    float aim_position[3] = {0.0f, 0.0f, 0.0f};
    float aim_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool trigger_down = false;
    float trigger_value = 0.0f;
    float thumbstick_y = 0.0f;
};

struct VrSessionInputState
{
    VrControllerInputState left;
    VrControllerInputState right;
    bool left_toggle_down = false;
    bool right_toggle_down = false;
};

// Copies the latest sampled controller state. The toggle function returns one edge-triggered
// press from either the left Frame d-pad-right or right Frame B binding and consumes that edge.
void vr_session_get_input_state(VrSessionInputState* state);
bool vr_session_consume_panel_toggle(void);
// Steam Frame left d-pad-down or right A is a one-shot playback-toggle command.
bool vr_session_consume_pause(void);
// Latest headset pose located at the most recent frame predicted display time.
// Position and orientation are in LOCAL space; orientation is x/y/z/w.
bool vr_session_get_head_pose(float position[3], float orientation_xyzw[4]);
// Copies the most recently submitted OpenXR Browser/menu quad pose in LOCAL space.
bool vr_session_get_panel_pose(float position[3], float orientation_xyzw[4]);

// Floating UI panel, submitted as an OpenXR quad layer in front of the video projection layer.
// Call vr_session_panel_begin() to acquire the panel swapchain image (it binds an FBO to it and
// clears it to transparent), draw the panel, then vr_session_panel_end() to restore the previous
// GL framebuffer/viewport state and release the image. The most recently released image keeps
// being shown every frame, so the panel only has to be redrawn when it changes. Returns false if
// the headset session is not running. Same thread rule as the rest of this API.
bool vr_session_panel_begin(int width, int height);
void vr_session_panel_end(void);
// Pose is in the OpenXR LOCAL reference space (meters, quaternion x/y/z/w). The quad faces +Z.
void vr_session_set_panel(bool visible, const float position[3], const float orientation_xyzw[4],
                          float width_m, float height_m);
// Sets the yaw/pitch offset and camera FOV used by the OpenXR video projection.
void vr_session_set_video_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees);
// Locks a perspective video plane (Mono, side-by-side, or top-bottom) to a world-space
// orientation so zooming does not make the image follow subsequent HMD yaw/pitch. Pass
// enabled=false to return to normal mapping.
void vr_session_set_flat_perspective_world_orientation(const float orientation_xyzw[4], bool enabled);
void vr_session_render_frame(unsigned int source_texture,
                             int source_width,
                             int source_height,
                             const VideoFormat& format);

#endif
