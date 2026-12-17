/*
 * media/vr_session.h - OpenXR instance/session lifecycle, input sampling, and stereo submission.
 *
 * DESIGN / WHY THE RUNTIME LAYER IS SEPARATE FROM THE RENDERER
 * -----------------------------------------------------------
 * OpenXR controls runtime events, predicted display timing, controller actions,
 * swapchains, and submitted projection/quad layers. vr_preview handles the actual
 * source-texture shader projection. Separating them keeps runtime state transitions
 * and headset timing out of shader code, while still allowing the session to ask the
 * renderer to draw each eye into the swapchain framebuffer.
 *
 * INITIALIZATION / STATE
 * ----------------------
 * vr_session_initialize() creates the OpenXR instance/system, graphics session,
 * eye swapchains, OpenGL interop resources, and supported environment blend mode.
 * A successful initialize does not necessarily mean the headset session is already
 * running; use is_initialized() and is_running() separately.
 *
 * vr_session_shutdown() requests session exit, processes the stopping transition, and
 * destroys swapchains/runtime/GL resources. Call on the GL-context thread after the
 * final frame has been submitted.
 *
 * vr_session_alpha_blend_available() reports whether the runtime supports both the
 * alpha and opaque modes required by AR switching. alpha_blend_enabled() reports the
 * current choice; set_alpha_blend_enabled() switches the submitted environment blend
 * mode and rejects enabling it when unsupported. Opaque/default remains the fallback.
 *
 * vr_session_get_recommended_eye_size(width, height) returns the maximum recommended
 * per-eye swapchain dimensions. vr_session_status() exposes the current status string.
 *
 * CONTROLLER / HEAD INPUT
 * -----------------------
 * VrControllerInputState stores the controller aim pose, physical grip pose, trigger,
 * manual-control selection button, squeeze/grip state, and thumbstick values for one
 * controller. VrSessionInputState contains left/right snapshots and panel-toggle states.
 * Thumbstick-click edges are exposed through vr_session_consume_zoom_reset() as one-shot
 * events. Pose positions/quaternions are in OpenXR LOCAL space; quaternion order is x/y/z/w.
 *
 * vr_session_get_input_state(state) copies the latest sampled action state.
 * vr_session_consume_panel_toggle() consumes one pending edge-triggered panel-toggle
 * command. vr_session_consume_pause() consumes one pending playback-toggle command.
 * These consume functions are one-shot event reads, not continuous button state.
 *
 * vr_session_get_head_pose(position, orientation) returns the latest predicted head
 * pose when valid. vr_session_get_panel_pose(position, orientation) copies the last
 * submitted Browser/menu quad pose in LOCAL coordinates.
 *
 * FLOATING UI QUADS
 * -----------------
 * vr_session_panel_begin(width, height) acquires/creates the panel swapchain image,
 * binds its framebuffer, and clears it transparent. Draw the ImGui panel while the
 * image is acquired, then call vr_session_panel_end() to restore previous GL state
 * and release the image. Do not omit end() after a successful begin(). The latest
 * released panel image remains displayed, so it need not be redrawn every headset
 * frame when its content is unchanged.
 *
 * vr_session_set_panel(visible, position, orientation, width_m, height_m) controls
 * the quad layer pose and dimensions in OpenXR LOCAL space (meters; quaternion x/y/z/w).
 * The quad faces +Z. Its visibility and pose are independent of the video projection.
 * The keyboard uses its own swapchain and quad layer so it can move independently over
 * the Browser without hiding or replacing it.
 *
 * VIDEO VIEW / FRAME SUBMISSION
 * -----------------------------
 * vr_session_set_video_view(yaw, pitch, fov) sets the view offsets used for the video
 * projection. vr_session_set_flat_perspective_world_orientation(orientation, enabled)
 * optionally locks a flat perspective plane to a world orientation so head movement
 * does not rotate the image after the lock is established.
 *
 * vr_session_render_frame(source_texture, source_size, format) performs the per-frame
 * OpenXR event/frame flow: wait for the predicted frame, locate views, acquire each
 * eye image, render it through vr_preview, release images, and submit the projection
 * layers (plus the independent Browser and keyboard quads when visible). This is the
 * central headset presentation call and belongs on the GL-context-owning render thread.
 *
 * THREADING / RESOURCE RULES
 * --------------------------
 * Every function that touches the session, swapchains, or GL state must run on the
 * thread owning the GLFW OpenGL context. Keep controller/status snapshots lightweight;
 * do not create a second thread to render or release swapchain images.
 */
#ifndef TRI_PLAYER_VR_SESSION_H
#define TRI_PLAYER_VR_SESSION_H

#include "media/video_format.h"

bool vr_session_initialize(void);
void vr_session_shutdown(void);
bool vr_session_is_initialized(void);
bool vr_session_is_running(void);
bool vr_session_alpha_blend_available(void);
bool vr_session_alpha_blend_enabled(void);
bool vr_session_set_alpha_blend_enabled(bool enabled);
bool vr_session_get_recommended_eye_size(int* width, int* height);
const char* vr_session_status(void);

struct VrControllerInputState
{
    bool aim_pose_valid = false;
    float aim_position[3] = {0.0f, 0.0f, 0.0f};
    float aim_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool grip_pose_valid = false;
    float grip_position[3] = {0.0f, 0.0f, 0.0f};
    float grip_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool trigger_down = false;
    float trigger_value = 0.0f;
    bool trigger_touch_active = false;
    bool trigger_touched = false;
    bool manual_toggle_down = false;
    bool grip_down = false;
    float grip_value = 0.0f;
    float thumbstick_x = 0.0f;
    float thumbstick_y = 0.0f;
};

struct VrSessionInputState
{
    VrControllerInputState left;
    VrControllerInputState right;
    bool left_toggle_down = false;
    bool right_toggle_down = false;
};

void vr_session_get_input_state(VrSessionInputState* state);
bool vr_session_consume_panel_toggle(void);
bool vr_session_consume_pause(void);
bool vr_session_consume_zoom_reset(void);
bool vr_session_get_head_pose(float position[3], float orientation_xyzw[4]);
bool vr_session_get_panel_pose(float position[3], float orientation_xyzw[4]);
float vr_session_get_panel_scale(void);
bool vr_session_panel_begin(int width, int height);
void vr_session_panel_end(void);
bool vr_session_keyboard_begin(int width, int height);
void vr_session_keyboard_end(void);
void vr_session_set_panel(bool visible, const float position[3], const float orientation_xyzw[4],
                          float width_m, float height_m);
void vr_session_set_keyboard(bool visible, const float position[3], const float orientation_xyzw[4],
                             float width_m, float height_m);
void vr_session_set_manual_control_scene_active(bool active);
void vr_session_set_manual_control_hand(int hand);
void vr_session_set_manual_control_cylinder(bool visible, const float position[3],
                                            const float orientation_xyzw[4]);
void vr_session_set_video_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees);
void vr_session_set_image_zoom(float zoom_scale);
void vr_session_set_flat_perspective_world_orientation(const float orientation_xyzw[4], bool enabled);
void vr_session_reset_image_anchor(void);
void vr_session_render_frame(unsigned int source_texture,
                             int source_width,
                             int source_height,
                             const VideoFormat& format,
                             bool image_source = false);

#endif
