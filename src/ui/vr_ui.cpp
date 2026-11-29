#include "ui/vr_ui.h"

#include "core/log.h"
#include "media/vr_session.h"
#include "media/vr_preview.h"
#include "media/media_player.h"
#include "media/video_format.h"
#include "ui/ui_desktop.h"
#include "browser/browser_view.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"

namespace
{

// Panel size in pixels (the ImGui "screen") and in meters (the quad in the world). The slightly
// smaller 1.70 m quad at 1.8 m keeps a readable pixel density with a less aggressive field of view.
constexpr int kPanelWidthPx = 1600;
constexpr int kPanelHeightPx = 1000;
constexpr float kPanelWidthM = 1.70f;
constexpr float kPanelHeightM = 1.0625f;

// The panel remains world-locked after it is placed. Stage 5c starts it in front of the HMD and
// re-spawns it only when it has become distant or is no longer in front of the user.
float g_panel_position[3] = {0.0f, 0.10f, -1.5f};
float g_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool g_panel_pose_initialized = false;

// Stage 5c menu policy: pause only when showing the panel caused the pause. An explicit user
// pause/play command or opening another file changes the media control revision and cancels auto-resume.
bool g_visibility_initialized = false;
bool g_session_was_running = false;
bool g_auto_paused_video = false;
uint64_t g_auto_pause_revision = 0;

// Redraw cap (default 60 Hz; override with TRI_PLAYER_VR_UI_HZ, 1-240). The runtime keeps showing
// the last submitted image between redraws, so this only limits how often the panel is repainted.
std::chrono::microseconds g_min_redraw_interval(16667); // 60 Hz default for responsive hover/click feedback

// Panel render statistics, logged every 5 s while the panel is redrawing.
int g_stat_count = 0;
double g_stat_sum_ms = 0.0;
double g_stat_max_ms = 0.0;
std::chrono::steady_clock::time_point g_stat_window_start = {};

ImGuiContext* g_context = nullptr;
bool g_failed = false;
bool g_env_checked = false;
bool g_enabled = true;
bool g_logged_active = false;
bool g_panel_visible = false; // Start each VR session with the floating menu hidden
bool g_active_left_hand = false; // right hand is the default pointer
bool g_previous_left_trigger = false;
bool g_previous_right_trigger = false;
bool g_last_mouse_down = false;
// Capture the Browser pointer to the controller that began a trigger drag.
// Keep it pressed until trigger-up, even when the ray leaves the panel bounds.
bool g_browser_pointer_drag_captured = false;
int g_browser_pointer_drag_hand = -1; // 0=left, 1=right
float g_browser_pointer_drag_x = 0.0f;
float g_browser_pointer_drag_y = 0.0f;
bool g_pointer_filter_initialized = false;
bool g_pointer_hand_initialized = false;
bool g_last_pointer_left_hand = false;
bool g_thumbstick_scroll_active = false;
bool g_thumbstick_scroll_left_hand = false;
float g_pending_scroll_delta = 0.0f;
float g_smoothed_pointer_x = 0.0f;
float g_smoothed_pointer_y = 0.0f;
std::chrono::steady_clock::time_point g_last_input_poll = {};
std::chrono::steady_clock::time_point g_last_render = {};
std::chrono::steady_clock::time_point g_last_slow_log = {};

// The headset video view mirrors the desktop preview's right-drag + wheel controls.
// While the VR panel is hidden, a held trigger turns controller pose deltas into yaw/pitch,
// and either thumbstick's vertical axis adjusts camera FOV (zoom).
float g_video_view_yaw = 0.0f;
float g_video_view_pitch = 0.0f;
float g_video_view_fov = 90.0f;
float g_flat_perspective_world_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool g_flat_perspective_world_orientation_valid = false;
bool g_flat_perspective_video_was_loaded = false;
char g_flat_perspective_last_file_name[260] = {};
bool g_video_view_dragging = false;
int g_video_view_drag_hand = -1; // 0=left, 1=right
bool g_suppress_panel_trigger_until_release = false;
float g_last_drag_yaw = 0.0f;
float g_last_drag_pitch = 0.0f;
bool g_video_view_drag_head_relative = false;

// The Browser is its own spatial window, with a pose independent from the VR Main Menu.
// Holding the trigger on its header enters point-to-place mode: the panel follows the controller
// aim ray at a physical depth, but its orientation is always billboarded toward the HMD. Controller
// rotation is never copied to the panel, so it cannot roll or turn edge-on while being repositioned.
bool g_browser_panel_positioning = false;
int g_browser_panel_positioning_hand = -1; // 0=left, 1=right
float g_browser_positioning_depth_m = 1.8f;
float g_browser_positioning_anchor_local[2] = {};

bool g_active_pose_is_browser = false;
bool g_menu_panel_pose_saved = false;
bool g_browser_panel_pose_saved = false;
float g_menu_panel_position[3] = {};
float g_menu_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_browser_panel_position[3] = {};
float g_browser_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};

// For flat perspective dragging, keep the head coordinate frame captured at drag start.
// Re-reading the live HMD pose on every input poll makes head turns look like
// controller motion and causes the video to drift while the user looks around.
bool g_drag_head_reference_valid = false;
float g_drag_head_inverse_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};

float dot3(const float a[3], const float b[3])
{

    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

void cross3(const float a[3], const float b[3], float out[3])
{

    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

void rotate_vector(const float q_in[4], const float v[3], float out[3])
{

    // Quaternion-vector rotation, with q stored as x/y/z/w.
    const float qv[3] = {q_in[0], q_in[1], q_in[2]};
    float t[3] = {};
    float cross_again[3] = {};
    cross3(qv, v, t);
    t[0] *= 2.0f;
    t[1] *= 2.0f;
    t[2] *= 2.0f;
    cross3(qv, t, cross_again);
    out[0] = v[0] + q_in[3] * t[0] + cross_again[0];
    out[1] = v[1] + q_in[3] * t[1] + cross_again[1];
    out[2] = v[2] + q_in[3] * t[2] + cross_again[2];
}

void quaternion_multiply(const float a[4], const float b[4], float out[4]);
void normalize_quaternion(float q[4]);

void make_panel_face_viewer(const float panel_position[3], const float head_position[3],
                            float orientation[4])
{
    const float toward_head[3] = {
        head_position[0] - panel_position[0],
        head_position[1] - panel_position[1],
        head_position[2] - panel_position[2]
    };
    const float horizontal = std::sqrt(toward_head[0] * toward_head[0] +
                                       toward_head[2] * toward_head[2]);
    const float yaw = std::atan2(toward_head[0], toward_head[2]);
    const float pitch = std::atan2(-toward_head[1], std::max(horizontal, 0.0001f));
    const float sy = std::sin(yaw * 0.5f);
    const float cy = std::cos(yaw * 0.5f);
    const float sp = std::sin(pitch * 0.5f);
    const float cp = std::cos(pitch * 0.5f);
    // Yaw + pitch only: no controller roll, tilt, or angular dragging is transferred.
    orientation[0] = cy * sp;
    orientation[1] = sy * cp;
    orientation[2] = -sy * sp;
    orientation[3] = cy * cp;
}

bool browser_panel_position_handle(float pixel_x, float pixel_y)
{
    // The Browser's own header is the placement handle; page content remains clickable.
    return pixel_y >= 8.0f && pixel_y <= 88.0f &&
           pixel_x >= 18.0f && pixel_x < static_cast<float>(kPanelWidthPx - 340);
}

void begin_browser_panel_positioning(int hand_index, const VrControllerInputState& hand,
                                     float pixel_x, float pixel_y)
{
    if (!hand.aim_pose_valid || hand_index < 0 || hand_index > 1)
        return;

    const float controller_forward[3] = {0.0f, 0.0f, -1.0f};
    float ray_direction[3] = {};
    rotate_vector(hand.aim_orientation, controller_forward, ray_direction);
    const float ray_length = std::sqrt(dot3(ray_direction, ray_direction));
    if (ray_length < 0.0001f)
        return;
    for (float& component : ray_direction) component /= ray_length;

    const float to_panel[3] = {
        g_panel_position[0] - hand.aim_position[0],
        g_panel_position[1] - hand.aim_position[1],
        g_panel_position[2] - hand.aim_position[2]
    };
    const float panel_local_normal[3] = {0.0f, 0.0f, 1.0f};
    float panel_normal[3] = {};
    rotate_vector(g_panel_orientation, panel_local_normal, panel_normal);
    const float ray_plane_denominator = dot3(ray_direction, panel_normal);
    const float ray_plane_depth = std::fabs(ray_plane_denominator) > 0.0001f
        ? dot3(to_panel, panel_normal) / ray_plane_denominator
        : 0.0f;
    const float euclidean_depth = std::sqrt(dot3(to_panel, to_panel));
    // pointer_hit has already confirmed that this ray intersects the Browser quad. Use that
    // exact intersection distance, not the projection to the quad center, so grabbing its left
    // or right side does not make the panel jump on the first held frame.
    g_browser_positioning_depth_m = std::clamp(
        ray_plane_depth > 0.25f ? ray_plane_depth : euclidean_depth, 0.65f, 4.0f);

    // Preserve the exact point on the header under the controller ray while it is being placed.
    g_browser_positioning_anchor_local[0] =
        (pixel_x / static_cast<float>(kPanelWidthPx) - 0.5f) * kPanelWidthM;
    g_browser_positioning_anchor_local[1] =
        (0.5f - pixel_y / static_cast<float>(kPanelHeightPx)) * kPanelHeightM;

    g_browser_panel_positioning = true;
    g_browser_panel_positioning_hand = hand_index;
    app_log("vr_ui", "Browser point-placement started (%s controller, depth %.2f m)",
            hand_index == 0 ? "left" : "right", g_browser_positioning_depth_m);
}

void end_browser_panel_positioning(void)
{
    if (g_browser_panel_positioning)
        app_log("vr_ui", "Browser point-placement ended at depth %.2f m",
                g_browser_positioning_depth_m);
    g_browser_panel_positioning = false;
    g_browser_panel_positioning_hand = -1;
}

float strongest_thumbstick_y(const VrSessionInputState& input)
{
    const float left_y = std::isfinite(input.left.thumbstick_y) ? input.left.thumbstick_y : 0.0f;
    const float right_y = std::isfinite(input.right.thumbstick_y) ? input.right.thumbstick_y : 0.0f;
    return std::fabs(left_y) >= std::fabs(right_y) ? left_y : right_y;
}

void update_browser_panel_positioning(const VrSessionInputState& input, double input_dt)
{
    if (!g_browser_panel_positioning || g_browser_panel_positioning_hand < 0 ||
        g_browser_panel_positioning_hand > 1)
        return;

    const VrControllerInputState& hand =
        g_browser_panel_positioning_hand == 0 ? input.left : input.right;
    if (!hand.trigger_down || !hand.aim_pose_valid)
        return;

    // Either stick adjusts real world-space depth while the trigger is held. Up brings the
    // panel closer; down moves it farther. No texture or browser resolution is changed.
    const float raw_depth = strongest_thumbstick_y(input);
    constexpr float kDepthDeadzone = 0.20f;
    if (std::fabs(raw_depth) > kDepthDeadzone)
    {
        const float magnitude = (std::fabs(raw_depth) - kDepthDeadzone) / (1.0f - kDepthDeadzone);
        const float normalized_depth = std::copysign(magnitude, raw_depth);
        g_browser_positioning_depth_m = std::clamp(
            g_browser_positioning_depth_m - normalized_depth * static_cast<float>(input_dt * 0.90),
            0.65f, 4.0f);
    }

    const float controller_forward[3] = {0.0f, 0.0f, -1.0f};
    float ray_direction[3] = {};
    rotate_vector(hand.aim_orientation, controller_forward, ray_direction);
    const float ray_length = std::sqrt(dot3(ray_direction, ray_direction));
    if (ray_length < 0.0001f)
        return;
    for (float& component : ray_direction) component /= ray_length;

    const float ray_anchor[3] = {
        hand.aim_position[0] + ray_direction[0] * g_browser_positioning_depth_m,
        hand.aim_position[1] + ray_direction[1] * g_browser_positioning_depth_m,
        hand.aim_position[2] + ray_direction[2] * g_browser_positioning_depth_m
    };

    float head_position[3] = {};
    float head_orientation[4] = {};
    if (!vr_session_get_head_pose(head_position, head_orientation))
        return;

    // Iteratively solve the center while the quad faces the viewer. Four passes keep the selected
    // local header point under the ray to sub-millimeter precision, even near the header edges.
    for (int pass = 0; pass < 4; ++pass)
    {
        float world_anchor_offset[3] = {};
        const float local_anchor[3] = {
            g_browser_positioning_anchor_local[0],
            g_browser_positioning_anchor_local[1], 0.0f
        };
        rotate_vector(g_panel_orientation, local_anchor, world_anchor_offset);
        for (int axis = 0; axis < 3; ++axis)
            g_panel_position[axis] = ray_anchor[axis] - world_anchor_offset[axis];
        make_panel_face_viewer(g_panel_position, head_position, g_panel_orientation);
    }
}

void update_browser_panel_facing_viewer(void)
{
    float head_position[3] = {};
    float head_orientation[4] = {};
    if (vr_session_get_head_pose(head_position, head_orientation))
        make_panel_face_viewer(g_panel_position, head_position, g_panel_orientation);
}

void save_active_panel_pose(void)
{
    if (!g_panel_pose_initialized)
        return;
    if (g_active_pose_is_browser)
    {
        std::memcpy(g_browser_panel_position, g_panel_position, sizeof(g_panel_position));
        std::memcpy(g_browser_panel_orientation, g_panel_orientation, sizeof(g_panel_orientation));
        g_browser_panel_pose_saved = true;
    }
    else
    {
        std::memcpy(g_menu_panel_position, g_panel_position, sizeof(g_panel_position));
        std::memcpy(g_menu_panel_orientation, g_panel_orientation, sizeof(g_panel_orientation));
        g_menu_panel_pose_saved = true;
    }
}

void switch_active_panel_pose(bool browser_page_active)
{
    if (browser_page_active == g_active_pose_is_browser)
        return;

    save_active_panel_pose();
    g_active_pose_is_browser = browser_page_active;
    const bool have_saved_pose = browser_page_active ? g_browser_panel_pose_saved : g_menu_panel_pose_saved;
    if (have_saved_pose)
    {
        const float* position = browser_page_active ? g_browser_panel_position : g_menu_panel_position;
        const float* orientation = browser_page_active ? g_browser_panel_orientation : g_menu_panel_orientation;
        std::memcpy(g_panel_position, position, sizeof(g_panel_position));
        std::memcpy(g_panel_orientation, orientation, sizeof(g_panel_orientation));
        g_panel_pose_initialized = true;
    }
    else
    {
        // The first time each surface is shown, place it in front of the user's current HMD pose.
        g_panel_pose_initialized = false;
    }
    app_log("vr_ui", "Active spatial surface changed to %s (independent pose)",
            browser_page_active ? "Browser" : "VR menu/video controls");
}

bool ray_to_panel(const VrControllerInputState& hand, float* pixel_x, float* pixel_y,
                  bool clamp_to_panel_bounds = false)
{

    if (!hand.aim_pose_valid || !pixel_x || !pixel_y)
    {

        return false;
    }

    const float panel_position[3] = {g_panel_position[0], g_panel_position[1], g_panel_position[2]};
    const float panel_orientation[4] = {g_panel_orientation[0], g_panel_orientation[1],
                                       g_panel_orientation[2], g_panel_orientation[3]};
    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    const float local_normal[3] = {0.0f, 0.0f, 1.0f};
    float ray_direction[3] = {};
    float panel_normal[3] = {};
    rotate_vector(hand.aim_orientation, local_forward, ray_direction);
    rotate_vector(panel_orientation, local_normal, panel_normal);

    const float denominator = dot3(ray_direction, panel_normal);
    // Only accept front-face intersections. The panel's visible side is its local +Z face.
    if (denominator >= -0.0001f)
    {

        return false;
    }

    const float to_panel[3] = {
        panel_position[0] - hand.aim_position[0],
        panel_position[1] - hand.aim_position[1],
        panel_position[2] - hand.aim_position[2]
    };
    const float distance = dot3(to_panel, panel_normal) / denominator;
    if (distance <= 0.0f || distance > 5.0f)
    {

        return false;
    }

    const float world_hit[3] = {
        hand.aim_position[0] + ray_direction[0] * distance,
        hand.aim_position[1] + ray_direction[1] * distance,
        hand.aim_position[2] + ray_direction[2] * distance
    };
    const float world_offset[3] = {
        world_hit[0] - panel_position[0],
        world_hit[1] - panel_position[1],
        world_hit[2] - panel_position[2]
    };
    // Transform the hit into panel-local coordinates with the inverse panel rotation.
    const float inverse_orientation[4] = {
        -panel_orientation[0], -panel_orientation[1],
        -panel_orientation[2], panel_orientation[3]
    };
    float local_hit[3] = {};
    rotate_vector(inverse_orientation, world_offset, local_hit);
    if (!clamp_to_panel_bounds &&
        (std::fabs(local_hit[0]) > kPanelWidthM * 0.5f ||
         std::fabs(local_hit[1]) > kPanelHeightM * 0.5f))
    {
        return false;
    }

    // While a trigger drag is captured, keep delivering pointer movement to
    // Chromium/ImGui at the nearest panel edge. This prevents leaving the quad
    // from generating an accidental mouse-up in the middle of text selection.
    const float local_x = clamp_to_panel_bounds
        ? std::clamp(local_hit[0], -kPanelWidthM * 0.5f, kPanelWidthM * 0.5f)
        : local_hit[0];
    const float local_y = clamp_to_panel_bounds
        ? std::clamp(local_hit[1], -kPanelHeightM * 0.5f, kPanelHeightM * 0.5f)
        : local_hit[1];
    *pixel_x = (local_x / kPanelWidthM + 0.5f) * kPanelWidthPx;
    *pixel_y = (0.5f - local_y / kPanelHeightM) * kPanelHeightPx;
    return true;
}

float wrap_degrees(float value)
{
    while (value > 180.0f) value -= 360.0f;
    while (value < -180.0f) value += 360.0f;
    return value;
}

bool get_orientation_aim_angles(const float orientation[4], float* yaw_degrees, float* pitch_degrees)
{
    if (!orientation || !yaw_degrees || !pitch_degrees)
    {
        return false;
    }

    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    float forward[3] = {};
    rotate_vector(orientation, local_forward, forward);
    const float horizontal = std::sqrt(forward[0] * forward[0] + forward[2] * forward[2]);
    constexpr float kRadiansToDegrees = 57.29577951308232f;
    *yaw_degrees = std::atan2(forward[0], -forward[2]) * kRadiansToDegrees;
    *pitch_degrees = std::atan2(forward[1], std::max(horizontal, 0.0001f)) * kRadiansToDegrees;
    return std::isfinite(*yaw_degrees) && std::isfinite(*pitch_degrees);
}

bool get_controller_aim_angles(const VrControllerInputState& hand, bool relative_to_head,
                               float* yaw_degrees, float* pitch_degrees)
{
    if (!hand.aim_pose_valid || !yaw_degrees || !pitch_degrees)
    {
        return false;
    }

    if (!relative_to_head)
    {
        return get_orientation_aim_angles(hand.aim_orientation, yaw_degrees, pitch_degrees);
    }

    // In flat/mono mode, interpret the controller direction in the headset's coordinate frame
    // captured when the trigger was pressed. Do not use the live HMD pose here: doing that makes
    // a head turn change the controller-relative angle even when the controller itself is still.
    if (!g_drag_head_reference_valid)
    {
        return false;
    }

    const float* inverse_head = g_drag_head_inverse_orientation;
    const float& ax = inverse_head[0];
    const float& ay = inverse_head[1];
    const float& az = inverse_head[2];
    const float& aw = inverse_head[3];
    const float& bx = hand.aim_orientation[0];
    const float& by = hand.aim_orientation[1];
    const float& bz = hand.aim_orientation[2];
    const float& bw = hand.aim_orientation[3];
    const float relative_orientation[4] = {
        aw * bx + ax * bw + ay * bz - az * by,
        aw * by - ax * bz + ay * bw + az * bx,
        aw * bz + ax * by - ay * bx + az * bw,
        aw * bw - ax * bx - ay * by - az * bz
    };
    return get_orientation_aim_angles(relative_orientation, yaw_degrees, pitch_degrees);
}

void quaternion_multiply(const float a[4], const float b[4], float out[4])
{
    const float result[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]
    };
    for (int i = 0; i < 4; ++i) out[i] = result[i];
}

void normalize_quaternion(float q[4])
{
    const float length_squared = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (length_squared < 0.000001f) return;
    const float inverse_length = 1.0f / std::sqrt(length_squared);
    for (int i = 0; i < 4; ++i) q[i] *= inverse_length;
}

// Preserve the screen's pointing direction while removing head/controller roll. A flat perspective
// video can still be aimed up or down, but its horizontal edge must remain level at every angle.
void make_level_yaw_pitch_orientation(const float source[4], float result[4])
{
    float normalized[4] = {source[0], source[1], source[2], source[3]};
    normalize_quaternion(normalized);

    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    float forward[3] = {};
    rotate_vector(normalized, local_forward, forward);
    const float horizontal = std::sqrt(forward[0] * forward[0] + forward[2] * forward[2]);
    // With the local forward axis at -Z, positive OpenXR yaw rotates that axis toward -X.
    const float yaw = std::atan2(-forward[0], -forward[2]);
    const float pitch = std::atan2(forward[1], std::max(horizontal, 0.0001f));

    const float sy = std::sin(yaw * 0.5f);
    const float cy = std::cos(yaw * 0.5f);
    const float sp = std::sin(pitch * 0.5f);
    const float cp = std::cos(pitch * 0.5f);
    // Quaternion q = yaw(Y) * pitch(X), with no roll component.
    result[0] = cy * sp;
    result[1] = sy * cp;
    result[2] = -sy * sp;
    result[3] = cy * cp;
}

void quaternion_from_axis_angle(float x, float y, float z, float degrees, float out[4])
{
    constexpr float kDegreesToRadians = 0.01745329251994329577f;
    const float half_angle = degrees * kDegreesToRadians * 0.5f;
    const float sine = std::sin(half_angle);
    out[0] = x * sine;
    out[1] = y * sine;
    out[2] = z * sine;
    out[3] = std::cos(half_angle);
}

void apply_flat_perspective_drag_delta(float yaw_delta, float pitch_delta)
{
    if (!g_flat_perspective_world_orientation_valid) return;

    // Match the established flat-perspective drag response: yaw follows controller yaw delta,
    // pitch moves opposite the controller's pitch delta.
    float yaw_rotation[4] = {};
    float pitch_rotation[4] = {};
    quaternion_from_axis_angle(0.0f, 1.0f, 0.0f, yaw_delta, yaw_rotation);
    quaternion_from_axis_angle(1.0f, 0.0f, 0.0f, -pitch_delta, pitch_rotation);
    float view_delta[4] = {};
    quaternion_multiply(pitch_rotation, yaw_rotation, view_delta);

    // The shader uses inverse(world-screen) * current-HMD. Applying the inverse view delta
    // to the captured world orientation makes this equivalent to the old drag adjustment.
    const float inverse_delta[4] = {
        -view_delta[0], -view_delta[1], -view_delta[2], view_delta[3]
    };
    float updated[4] = {};
    float updated_with_roll[4] = {};
    quaternion_multiply(g_flat_perspective_world_orientation, inverse_delta, updated_with_roll);
    make_level_yaw_pitch_orientation(updated_with_roll, updated);
    for (int i = 0; i < 4; ++i) g_flat_perspective_world_orientation[i] = updated[i];
    vr_session_set_flat_perspective_world_orientation(g_flat_perspective_world_orientation, true);
}

bool anchor_flat_perspective_view_to_head(void)
{
    float head_position[3] = {};
    float head_orientation[4] = {};
    if (!vr_session_get_head_pose(head_position, head_orientation))
    {
        return false;
    }

    // HMD poses include roll. The perspective screen follows the user's look direction, but remains
    // level rather than inheriting a tilted horizon from the headset.
    make_level_yaw_pitch_orientation(head_orientation, g_flat_perspective_world_orientation);
    g_flat_perspective_world_orientation_valid = true;
    // With a captured world orientation, no additional head-relative yaw/pitch offset is needed.
    g_video_view_yaw = 0.0f;
    g_video_view_pitch = 0.0f;
    vr_session_set_flat_perspective_world_orientation(g_flat_perspective_world_orientation, true);
    app_log("vr_ui", "Flat perspective screen world-locked to current HMD look direction");
    return true;
}

void begin_video_view_drag(int hand_index, const VrControllerInputState& hand,
                           bool relative_to_head, bool capture_head_reference = true)
{
    if (relative_to_head && capture_head_reference)
    {
        float head_position[3] = {};
        float head_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        if (!vr_session_get_head_pose(head_position, head_orientation))
        {
            g_drag_head_reference_valid = false;
            return;
        }
        g_drag_head_inverse_orientation[0] = -head_orientation[0];
        g_drag_head_inverse_orientation[1] = -head_orientation[1];
        g_drag_head_inverse_orientation[2] = -head_orientation[2];
        g_drag_head_inverse_orientation[3] = head_orientation[3];
        g_drag_head_reference_valid = true;
    }
    else if (!relative_to_head)
    {
        g_drag_head_reference_valid = false;
    }

    if (!get_controller_aim_angles(hand, relative_to_head, &g_last_drag_yaw, &g_last_drag_pitch))
    {
        return;
    }
    g_video_view_dragging = true;
    g_video_view_drag_hand = hand_index;
    g_video_view_drag_head_relative = relative_to_head;
    app_log("vr_ui", "Video view drag started (%s controller)", hand_index == 0 ? "left" : "right");
}

void end_video_view_drag(void)
{
    if (g_video_view_dragging)
    {
        app_log("vr_ui", "Video view drag stopped");
    }
    g_video_view_dragging = false;
    g_video_view_drag_hand = -1;
    g_video_view_drag_head_relative = false;
    g_drag_head_reference_valid = false;
}

bool get_head_pose(float position[3], float orientation[4])
{

    return vr_session_get_head_pose(position, orientation);
}

void spawn_panel_in_front_of_head(const float head_position[3], const float head_orientation[4])
{

    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    float forward[3] = {};
    rotate_vector(head_orientation, local_forward, forward);
    const float forward_length = std::sqrt(dot3(forward, forward));
    if (forward_length < 0.001f)
    {
        forward[0] = 0.0f;
        forward[1] = 0.0f;
        forward[2] = -1.0f;
    }
    else
    {
        forward[0] /= forward_length;
        forward[1] /= forward_length;
        forward[2] /= forward_length;
    }

    // Give the panel a little more viewing distance and a smaller angular footprint. The old
    // 1.8 x 1.125 m quad at 1.4 m subtended about 65 x 44 degrees, which can feel too close or
    // difficult to fuse when looking toward its upper/lower edges.
    constexpr float kSpawnDistanceM = 1.8f;
    constexpr float kBelowLookPointM = 0.18f;
    constexpr float kAdditionalDropPerUpwardLook = 0.45f;
    constexpr float kMaximumAdditionalDropM = 0.30f;
    // When the user is already looking upward, place the menu a little lower than the
    // natural head-forward point so they do not have to look even higher to read it.
    const float additional_upward_look_drop = std::min(
        std::max(0.0f, forward[1]) * kAdditionalDropPerUpwardLook,
        kMaximumAdditionalDropM);
    g_panel_position[0] = head_position[0] + forward[0] * kSpawnDistanceM;
    g_panel_position[1] = head_position[1] + forward[1] * kSpawnDistanceM -
                          kBelowLookPointM - additional_upward_look_drop;
    g_panel_position[2] = head_position[2] + forward[2] * kSpawnDistanceM;

    // Aim the quad directly back toward the HMD in yaw and pitch, but never apply head roll.
    // Do not clamp pitch: doing so makes the panel oblique when it is placed well above/below
    // the viewer, especially when the viewer is already looking up or down.
    float toward_head[3] = {
        head_position[0] - g_panel_position[0],
        head_position[1] - g_panel_position[1],
        head_position[2] - g_panel_position[2]
    };
    const float normal_length = std::sqrt(dot3(toward_head, toward_head));
    if (normal_length > 0.001f)
    {
        toward_head[0] /= normal_length;
        toward_head[1] /= normal_length;
        toward_head[2] /= normal_length;
    }
    const float yaw = std::atan2(toward_head[0], toward_head[2]);
    const float horizontal_to_head = std::sqrt(toward_head[0] * toward_head[0] +
                                                toward_head[2] * toward_head[2]);
    const float pitch = std::atan2(-toward_head[1], std::max(horizontal_to_head, 0.0001f));
    const float sy = std::sin(yaw * 0.5f);
    const float cy = std::cos(yaw * 0.5f);
    const float sp = std::sin(pitch * 0.5f);
    const float cp = std::cos(pitch * 0.5f);
    // Quaternion q = yaw(Y) * pitch(X). This keeps the panel's horizontal axis level.
    g_panel_orientation[0] = cy * sp;
    g_panel_orientation[1] = sy * cp;
    g_panel_orientation[2] = -sy * sp;
    g_panel_orientation[3] = cy * cp;
    g_panel_pose_initialized = true;

    app_log("vr_ui", "Panel placed in front of HMD at (%.2f, %.2f, %.2f), yaw %.1f deg pitch %.1f deg",
            g_panel_position[0], g_panel_position[1], g_panel_position[2],
            yaw * 57.2957795f, pitch * 57.2957795f);
}

void ensure_panel_pose_near_head(void)
{

    float head_position[3] = {};
    float head_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (!get_head_pose(head_position, head_orientation))
    {

        return;
    }

    if (!g_panel_pose_initialized)
    {
        spawn_panel_in_front_of_head(head_position, head_orientation);
    }
    save_active_panel_pose();
}

void pause_video_for_visible_menu(void)
{

    g_auto_paused_video = false;
    const MediaPlayerState& state = media_player_get_state();
    if (!state.loaded || state.paused)
    {

        app_log("vr_ui", "Menu shown; playback was already paused or no video was loaded");
        return;
    }

    media_player_set_paused(true);
    g_auto_paused_video = true;
    g_auto_pause_revision = media_player_get_control_revision();
    app_log("vr_ui", "Menu shown; video auto-paused at %.2f s", state.position_seconds);
}

void resume_video_after_hidden_menu(void)
{

    if (!g_auto_paused_video)
    {

        return;
    }

    const MediaPlayerState& state = media_player_get_state();
    const bool user_changed_playback =
        media_player_get_control_revision() != g_auto_pause_revision;
    if (!user_changed_playback && state.loaded)
    {

        media_player_set_paused(false);
        app_log("vr_ui", "Menu hidden; resuming video paused automatically by the VR menu");
    }
    else
    {

        app_log("vr_ui", "Menu hidden; preserving playback state changed while menu was open");
    }
    g_auto_paused_video = false;
}

bool create_context(void)
{

    ImGuiContext* previous = ImGui::GetCurrentContext();
    g_context = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_context);

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // never touch the desktop's imgui.ini
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ui_apply_style();

    const bool ok = ImGui_ImplOpenGL3_Init("#version 130");
    if (!ok)
    {

        ImGui::DestroyContext(g_context);
        g_context = nullptr;
    }
    ImGui::SetCurrentContext(previous);
    return ok;
}

}

void vr_ui_render(void)
{

    if (!g_env_checked)
    {

        g_env_checked = true;
        const char* value = std::getenv("TRI_PLAYER_VR_UI");
        if (value && value[0] == '0')
        {

            g_enabled = false;
            app_log("vr_ui", "Disabled by TRI_PLAYER_VR_UI=0");
        }
        const char* hz_text = std::getenv("TRI_PLAYER_VR_UI_HZ");
        if (hz_text && hz_text[0])
        {

            const double hz = std::atof(hz_text);
            if (hz >= 1.0 && hz <= 240.0)
            {

                g_min_redraw_interval = std::chrono::microseconds(static_cast<long long>(1.0e6 / hz));
                app_log("vr_ui", "Panel redraw cap %.0f Hz (TRI_PLAYER_VR_UI_HZ)", hz);
            }
        }
    }

    if (g_failed || !g_enabled)
    {

        return;
    }

    const bool session_running = vr_session_is_running();
    if (!session_running)
    {
        // With no active headset session, the desktop Browser surface owns capture again.
        browser_view_set_capture_visible(browser_view_is_open());
        // Do not carry a held-controller drag across an OpenXR stop/restart transition.
        end_video_view_drag();
        end_browser_panel_positioning();
        g_previous_left_trigger = false;
        g_previous_right_trigger = false;
        ui_vr_ar_color_sampling_cancel();
        if (g_session_was_running)
        {

            // If the XR session ends while the menu had auto-paused playback, the menu is no
            // longer visible to the user; restore playback unless a user command superseded it.
            resume_video_after_hidden_menu();
            g_visibility_initialized = false;
            g_panel_pose_initialized = false;
            g_active_pose_is_browser = false;
            g_menu_panel_pose_saved = false;
            g_browser_panel_pose_saved = false;
        }
        g_session_was_running = false;
        return;
    }
    // Every new OpenXR session starts with the floating menu hidden. When the user
    // toggles it back on, the show path re-anchors it to the headset's current look pose.
    if (!g_session_was_running)
    {
        g_panel_visible = false;
        g_panel_pose_initialized = false;
        g_active_pose_is_browser = false;
        g_menu_panel_pose_saved = false;
        g_browser_panel_pose_saved = false;
        g_visibility_initialized = false;
        app_log("vr_ui", "New VR session; floating menu starts hidden");
    }
    g_session_was_running = true;

    if (!g_context && !create_context())
    {

        g_failed = true;
        app_log("vr_ui", "Failed to initialize the VR panel ImGui context; VR panel disabled");
        return;
    }

    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_context);
    ImGuiIO& io = ImGui::GetIO();

    // The panel is intentionally hidden on session entry. Keep this transition handling
    // consistent if the default is ever changed back to visible.
    if (!g_visibility_initialized)
    {

        g_visibility_initialized = true;
        if (g_panel_visible)
        {

            g_panel_pose_initialized = false;
            pause_video_for_visible_menu();
        }
    }

    // Consume a one-shot edge generated by xrSyncActions in the previous completed OpenXR frame.
    // During background sampling the same button safely cancels selection without toggling the UI.
    if (vr_session_consume_panel_toggle())
    {
        if (ui_vr_ar_color_sampling_active())
        {
            ui_vr_ar_color_sampling_cancel();
            app_log("vr_ui", "AR background sampling cancelled by controller menu toggle");
        }
        else
        {
            g_panel_visible = !g_panel_visible;
            if (!g_panel_visible) end_browser_panel_positioning();
            app_log("vr_ui", "VR panel %s by controller toggle", g_panel_visible ? "shown" : "hidden");
            if (g_panel_visible)
            {
                // The menu re-anchors when shown; the Browser keeps its independent floating pose.
                if (!ui_vr_browser_page_active())
                {
                    g_panel_pose_initialized = false;
                    g_menu_panel_pose_saved = false;
                }
                ensure_panel_pose_near_head();
                pause_video_for_visible_menu();
            }
            else
            {
                resume_video_after_hidden_menu();
            }
        }
    }

    // Left Frame d-pad-down and right Frame A are two physical bindings for the same
    // play/pause toggle. During sampling, use this action as a safe cancel instead.
    const bool pause_action_pressed = vr_session_consume_pause();
    if (pause_action_pressed && ui_vr_ar_color_sampling_active())
    {
        ui_vr_ar_color_sampling_cancel();
        app_log("vr_ui", "AR background sampling cancelled by playback button");
    }
    else if (pause_action_pressed)
    {
        const MediaPlayerState& state = media_player_get_state();
        if (state.loaded)
        {
            const bool pause_playback = !state.paused;
            media_player_set_paused(pause_playback);
            app_log("vr_ui", "Playback toggled by controller to %s",
                    pause_playback ? "paused" : "playing");
        }
        else
        {
            app_log("vr_ui", "Controller playback toggle ignored; no video is loaded");
        }

        if (g_panel_visible)
        {
            g_panel_visible = false;
            app_log("vr_ui", "VR panel hidden by controller playback toggle");
            // The explicit media command increments the playback revision, so this clears the
            // menu's auto-pause bookkeeping without overriding the user's new playback state.
            resume_video_after_hidden_menu();
        }
    }

    const bool browser_page_active = ui_vr_browser_page_active();
    switch_active_panel_pose(browser_page_active);

    if (g_panel_visible)
    {
        // The Browser is an independent spatial surface, not a transform of the Main Menu panel.
        // It continuously faces the HMD position; only its center is changed by the controller ray.
        ensure_panel_pose_near_head();
        if (browser_page_active && !g_browser_panel_positioning)
            update_browser_panel_facing_viewer();
        save_active_panel_pose();
    }

    VrSessionInputState input = {};
    vr_session_get_input_state(&input);

    const VideoFormat current_video_format = video_format_get();
    const MediaPlayerState& current_player_state = media_player_get_state();
    const bool flat_perspective_view =
        current_video_format.projection == VrProjection::Perspective;
    if (!flat_perspective_view || !current_player_state.loaded)
    {
        // A perspective-screen world pose belongs to the currently loaded perspective video.
        // Clear it when no such video is active so the next load anchors to the viewer's current pose.
        g_flat_perspective_world_orientation_valid = false;
        g_flat_perspective_video_was_loaded = false;
        g_flat_perspective_last_file_name[0] = '\0';
        vr_session_set_flat_perspective_world_orientation(nullptr, false);
    }
    else
    {
        // Previously the screen was anchored only when the user first grabbed it with a
        // trigger. Until then it could behave head-relative. Capture the same level yaw/pitch
        // pose as soon as a perspective video is loaded, retrying until an HMD pose is available.
        const bool new_video = !g_flat_perspective_video_was_loaded ||
                               std::strcmp(g_flat_perspective_last_file_name,
                                           current_player_state.file_name) != 0;
        if (!g_flat_perspective_world_orientation_valid || new_video)
        {
            if (anchor_flat_perspective_view_to_head())
            {
                g_flat_perspective_video_was_loaded = true;
                std::snprintf(g_flat_perspective_last_file_name,
                              sizeof(g_flat_perspective_last_file_name), "%s",
                              current_player_state.file_name);
            }
        }
        else
        {
            vr_session_set_flat_perspective_world_orientation(g_flat_perspective_world_orientation, true);
        }
    }

    const auto input_now = std::chrono::steady_clock::now();
    double input_dt = g_last_input_poll == std::chrono::steady_clock::time_point{}
        ? 1.0 / 90.0
        : std::chrono::duration<double>(input_now - g_last_input_poll).count();
    if (input_dt < 0.001) input_dt = 0.001;
    if (input_dt > 0.05) input_dt = 0.05;
    g_last_input_poll = input_now;

    const bool left_pressed_edge = input.left.trigger_down && !g_previous_left_trigger;
    const bool right_pressed_edge = input.right.trigger_down && !g_previous_right_trigger;
    if (left_pressed_edge) g_active_left_hand = true;
    if (right_pressed_edge) g_active_left_hand = false;
    g_previous_left_trigger = input.left.trigger_down;
    g_previous_right_trigger = input.right.trigger_down;

    // Background sampling takes over the trigger while its lightweight prompt is shown.
    // This prevents a trigger press from grabbing the video or clicking through the prompt.
    const bool ar_sampling_mode = ui_vr_ar_color_sampling_active();
    // Pause CDP screencast while the Browser quad is hidden or another VR page is shown.
    browser_view_set_capture_visible(g_panel_visible && browser_page_active && browser_view_is_open());
    if (!browser_page_active) end_browser_panel_positioning();
    if (ar_sampling_mode)
    {
        end_video_view_drag();
        end_browser_panel_positioning();
        float head_position[3] = {};
        float head_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const bool head_pose_valid = vr_session_get_head_pose(head_position, head_orientation);
        const float controller_forward[3] = {0.0f, 0.0f, -1.0f};

        // Keep the selected controller's pointer on the video so the user can see exactly
        // which background patch its aim ray intersects before pressing the trigger.
        const VrControllerInputState* sample_hand = left_pressed_edge ? &input.left
            : (right_pressed_edge ? &input.right : nullptr);
        if (left_pressed_edge) g_active_left_hand = true;
        else if (right_pressed_edge) g_active_left_hand = false;
        const VrControllerInputState& cursor_hand = g_active_left_hand ? input.left : input.right;
        if (cursor_hand.aim_pose_valid && head_pose_valid)
        {
            float cursor_ray[3] = {};
            rotate_vector(cursor_hand.aim_orientation, controller_forward, cursor_ray);
            vr_preview_set_color_sampling_cursor_from_ray(
                cursor_hand.aim_position, cursor_ray, head_position, head_orientation,
                g_flat_perspective_world_orientation,
                flat_perspective_view && g_flat_perspective_world_orientation_valid,
                g_video_view_yaw, g_video_view_pitch, g_video_view_fov);
        }
        else
        {
            vr_preview_clear_color_sampling_cursor();
        }

        if (sample_hand)
        {
            float ray_direction_world[3] = {};
            float sampled_color[3] = {};
            float sampled_color_radius = 0.0f;
            bool sampled = false;
            if (sample_hand->aim_pose_valid && head_pose_valid)
            {
                rotate_vector(sample_hand->aim_orientation, controller_forward, ray_direction_world);
                sampled = vr_preview_sample_color_region_from_ray(
                    sample_hand->aim_position, ray_direction_world, head_position, head_orientation,
                    g_flat_perspective_world_orientation,
                    flat_perspective_view && g_flat_perspective_world_orientation_valid,
                    g_video_view_yaw, g_video_view_pitch, g_video_view_fov,
                    sampled_color, &sampled_color_radius);
            }
            if (sampled)
            {
                ui_vr_ar_color_sampling_record(sampled_color, sampled_color_radius);
                app_log("vr_ui", "AR background sample captured using %s controller",
                        left_pressed_edge ? "left" : "right");
                // The third sample exits selector mode. Do not let that same held trigger
                // become a click on the panel that reappears on the next redraw.
                if (!ui_vr_ar_color_sampling_active())
                {
                    g_suppress_panel_trigger_until_release = true;
                    vr_preview_clear_color_sampling_cursor();
                }
            }
            else
            {
                ui_vr_ar_color_sampling_note_invalid();
            }
        }
    }
    else
    {
        vr_preview_clear_color_sampling_cursor();
        // When the menu is hidden, holding either controller trigger turns controller rotation
        // into the same yaw/pitch adjustment as right-dragging the desktop preview. We require a
        // fresh press edge, so a trigger used to click/dismiss a menu cannot unexpectedly start a drag.
        if (g_panel_visible)
        {
            end_video_view_drag();
        }
        else if (!g_video_view_dragging)
        {
            if (left_pressed_edge)
            {
                if (flat_perspective_view)
                {
                    anchor_flat_perspective_view_to_head();
                }
                begin_video_view_drag(0, input.left, flat_perspective_view);
            }
            else if (right_pressed_edge)
            {
                if (flat_perspective_view)
                {
                    anchor_flat_perspective_view_to_head();
                }
                begin_video_view_drag(1, input.right, flat_perspective_view);
            }
        }
    }

    if (g_video_view_dragging)
    {
        const VrControllerInputState& drag_hand =
            g_video_view_drag_hand == 0 ? input.left : input.right;
        if (!drag_hand.trigger_down)
        {
            // If the other trigger is already held, transfer control without a view jump.
            const int other_hand_index = 1 - g_video_view_drag_hand;
            const VrControllerInputState& other_hand = other_hand_index == 0 ? input.left : input.right;
            if (other_hand.trigger_down)
            {
                begin_video_view_drag(other_hand_index, other_hand,
                                      g_video_view_drag_head_relative, false);
            }
            else
            {
                end_video_view_drag();
            }
        }
        else
        {
            float current_yaw = 0.0f;
            float current_pitch = 0.0f;
            if (get_controller_aim_angles(drag_hand, g_video_view_drag_head_relative,
                                          &current_yaw, &current_pitch))
            {
                const float yaw_delta = wrap_degrees(current_yaw - g_last_drag_yaw);
                const float pitch_delta = current_pitch - g_last_drag_pitch;
                if (g_video_view_drag_head_relative && flat_perspective_view)
                {
                    // Flat perspective video uses a captured world-space screen orientation. Dragging
                    // rotates that screen; subsequent head movement is then measured against
                    // the fixed world orientation instead of dragging the image with the HMD.
                    apply_flat_perspective_drag_delta(yaw_delta, pitch_delta);
                }
                else
                {
                    // Controller aim yaw is measured with the opposite sign to the shader's
                    // media-view yaw. Apply the inverse delta for the remaining non-perspective projections so
                    // dragging the controller left moves the viewed content left (and vice versa).
                    g_video_view_yaw = wrap_degrees(g_video_view_yaw - yaw_delta);
                    // Preserve the established vertical response for the existing stereo layouts.
                    const float pitch_adjustment = current_video_format.stereo == VrStereo::SideBySide
                        ? pitch_delta : -pitch_delta;
                    g_video_view_pitch = std::clamp(g_video_view_pitch + pitch_adjustment, -89.0f, 89.0f);
                }
                g_last_drag_yaw = current_yaw;
                g_last_drag_pitch = current_pitch;
            }
        }
    }

    // Either thumbstick can zoom the hidden-menu video view. Use the stronger of the two
    // vertical axes so holding both sticks does not double the zoom rate.
    if (!g_panel_visible && !ar_sampling_mode)
    {
        const float left_zoom = std::isfinite(input.left.thumbstick_y) ? input.left.thumbstick_y : 0.0f;
        const float right_zoom = std::isfinite(input.right.thumbstick_y) ? input.right.thumbstick_y : 0.0f;
        const float zoom_input = std::fabs(left_zoom) >= std::fabs(right_zoom) ? left_zoom : right_zoom;
        constexpr float kZoomDeadzone = 0.18f;
        constexpr float kZoomRateDegreesPerSecond = 38.0f;
        if (std::fabs(zoom_input) > kZoomDeadzone)
        {
            const float magnitude = (std::fabs(zoom_input) - kZoomDeadzone) / (1.0f - kZoomDeadzone);
            const float normalized_zoom = std::copysign(magnitude, zoom_input);
            // Positive/up is zoom-in (smaller FOV), consistent with desktop mouse-wheel-up.
            g_video_view_fov = std::clamp(
                g_video_view_fov - normalized_zoom * static_cast<float>(input_dt * kZoomRateDegreesPerSecond),
                35.0f, 120.0f);
        }
    }
    vr_session_set_video_view(g_video_view_yaw, g_video_view_pitch, g_video_view_fov);

    float left_x = 0.0f;
    float left_y = 0.0f;
    float right_x = 0.0f;
    float right_y = 0.0f;
    bool left_hit = !ar_sampling_mode && ray_to_panel(input.left, &left_x, &left_y);
    bool right_hit = !ar_sampling_mode && ray_to_panel(input.right, &right_x, &right_y);

    // Do not switch hands mid-drag. The controller that pressed the trigger
    // owns the pointer until its matching release edge.
    if (g_browser_pointer_drag_captured &&
        (!browser_page_active || !g_panel_visible || ar_sampling_mode))
    {
        // If the Browser surface disappears mid-gesture, suppress the rest of
        // this trigger press rather than transferring it to another UI surface.
        g_browser_pointer_drag_captured = false;
        g_browser_pointer_drag_hand = -1;
        g_suppress_panel_trigger_until_release = true;
    }

    if (g_browser_pointer_drag_captured)
    {
        g_active_left_hand = (g_browser_pointer_drag_hand == 0);
    }
    else if (g_active_left_hand && !left_hit && right_hit)
    {
        g_active_left_hand = false;
    }
    else if (!g_active_left_hand && !right_hit && left_hit)
    {
        g_active_left_hand = true;
    }

    bool pointer_hit = g_active_left_hand ? left_hit : right_hit;
    float raw_pointer_x = g_active_left_hand ? left_x : right_x;
    float raw_pointer_y = g_active_left_hand ? left_y : right_y;
    int active_hand_index = g_active_left_hand ? 0 : 1;
    const VrControllerInputState* active_hand = g_active_left_hand ? &input.left : &input.right;
    bool active_pressed_edge = active_hand_index == 0 ? left_pressed_edge : right_pressed_edge;

    // A trigger press on the Browser header starts point-to-place mode. The panel follows the
    // controller's aim ray at a fixed physical depth; it is NOT rotated with the controller.
    // The webpage remains clickable everywhere else, including its own video controls.
    if (browser_page_active && g_panel_visible && !ar_sampling_mode &&
        !g_browser_panel_positioning && pointer_hit && active_pressed_edge && active_hand->trigger_down &&
        browser_panel_position_handle(raw_pointer_x, raw_pointer_y))
    {
        begin_browser_panel_positioning(active_hand_index, *active_hand, raw_pointer_x, raw_pointer_y);
        g_suppress_panel_trigger_until_release = true;
    }

    if (g_browser_panel_positioning)
    {
        const VrControllerInputState& placement_hand =
            g_browser_panel_positioning_hand == 0 ? input.left : input.right;
        if (!placement_hand.trigger_down)
        {
            end_browser_panel_positioning();
        }
        else
        {
            update_browser_panel_positioning(input, input_dt);
            left_hit = !ar_sampling_mode && ray_to_panel(input.left, &left_x, &left_y);
            right_hit = !ar_sampling_mode && ray_to_panel(input.right, &right_x, &right_y);
            pointer_hit = g_browser_panel_positioning_hand == 0 ? left_hit : right_hit;
            raw_pointer_x = g_browser_panel_positioning_hand == 0 ? left_x : right_x;
            raw_pointer_y = g_browser_panel_positioning_hand == 0 ? left_y : right_y;
            save_active_panel_pose();
        }
    }

    if (!input.left.trigger_down && !input.right.trigger_down)
        g_suppress_panel_trigger_until_release = false;

    // Start capture only for an ordinary Browser-panel click (not the header's
    // panel-placement gesture). Address-bar and webpage drags now share the same
    // uninterrupted trigger lifecycle.
    if (browser_page_active && g_panel_visible && !ar_sampling_mode &&
        !g_browser_panel_positioning && !g_suppress_panel_trigger_until_release &&
        !g_browser_pointer_drag_captured && pointer_hit && active_pressed_edge &&
        active_hand->trigger_down)
    {
        g_browser_pointer_drag_captured = true;
        g_browser_pointer_drag_hand = active_hand_index;
        g_browser_pointer_drag_x = raw_pointer_x;
        g_browser_pointer_drag_y = raw_pointer_y;
        app_log("vr_ui", "Browser pointer drag captured (%s controller)",
                active_hand_index == 0 ? "left" : "right");
    }

    // While captured, project the same controller onto the infinite panel plane
    // and clamp to the quad edges. If the plane is temporarily unavailable,
    // retain the last valid point and still keep the trigger pressed.
    if (g_browser_pointer_drag_captured)
    {
        g_active_left_hand = (g_browser_pointer_drag_hand == 0);
        active_hand_index = g_browser_pointer_drag_hand;
        active_hand = active_hand_index == 0 ? &input.left : &input.right;
        active_pressed_edge = active_hand_index == 0 ? left_pressed_edge : right_pressed_edge;
        float drag_x = g_browser_pointer_drag_x;
        float drag_y = g_browser_pointer_drag_y;
        if (ray_to_panel(*active_hand, &drag_x, &drag_y, true))
        {
            g_browser_pointer_drag_x = drag_x;
            g_browser_pointer_drag_y = drag_y;
        }
        raw_pointer_x = g_browser_pointer_drag_x;
        raw_pointer_y = g_browser_pointer_drag_y;
        pointer_hit = g_panel_visible;
    }

    // Smooth the ray's final panel-space intersection, not the OpenXR pose itself. This keeps
    // cursor hit-testing and the visible reticle aligned while dampening tiny controller jitter.
    // Fast deliberate movements automatically use a shorter time constant to avoid a sluggish feel.
    const bool hand_changed = g_pointer_hand_initialized &&
                              (g_last_pointer_left_hand != g_active_left_hand);
    g_pointer_hand_initialized = true;
    g_last_pointer_left_hand = g_active_left_hand;
    if (!pointer_hit || !g_panel_visible)
    {
        g_pointer_filter_initialized = false;
    }
    else if (!g_pointer_filter_initialized || hand_changed)
    {
        g_smoothed_pointer_x = raw_pointer_x;
        g_smoothed_pointer_y = raw_pointer_y;
        g_pointer_filter_initialized = true;
    }
    else
    {
        const float dx = raw_pointer_x - g_smoothed_pointer_x;
        const float dy = raw_pointer_y - g_smoothed_pointer_y;
        const float distance = std::sqrt(dx * dx + dy * dy);
        // Keep only a light filter: the panel now redraws at 60 Hz by default, so a long
        // time constant would add noticeable hover latency on top of the frame cadence.
        // Small corrections settle quickly; broad sweeps track almost immediately.
        if (distance >= 0.45f)
        {
            const float time_constant = distance >= 24.0f ? 0.004f : 0.012f;
            const float alpha = 1.0f - std::exp(-static_cast<float>(input_dt) / time_constant);
            g_smoothed_pointer_x += dx * alpha;
            g_smoothed_pointer_y += dy * alpha;
        }
    }
    const float pointer_x = g_smoothed_pointer_x;
    const float pointer_y = g_smoothed_pointer_y;
    const bool mouse_down = g_panel_visible && pointer_hit && active_hand->trigger_down &&
                            !g_suppress_panel_trigger_until_release && !g_browser_panel_positioning;

    // Feed ImGui's queued input events every application frame, not just at the panel redraw cap.
    // This preserves short trigger clicks between 30 Hz (or user-configured) UI redraws.
    if (g_panel_visible && pointer_hit)
    {

        io.AddMousePosEvent(pointer_x, pointer_y);
    }
    else
    {

        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
    if (mouse_down != g_last_mouse_down)
    {
        io.AddMouseButtonEvent(0, mouse_down);
        g_last_mouse_down = mouse_down;
    }
    if (g_browser_pointer_drag_captured && !active_hand->trigger_down)
    {
        app_log("vr_ui", "Browser pointer drag released");
        g_browser_pointer_drag_captured = false;
        g_browser_pointer_drag_hand = -1;
    }
    // Thumbstick scroll uses a deliberate deadzone so small stick drift does not
    // keep scrolling after the user releases it. Renormalize the usable range so
    // the full physical deflection remains available, and use a stronger rate to
    // make browsing large folders practical in VR.
    constexpr float kScrollDeadzone = 0.22f;
    constexpr float kScrollRate = 18.0f; // about 3x the previous rate
    const float raw_scroll = active_hand->thumbstick_y;
    const float raw_scroll_magnitude = std::fabs(raw_scroll);
    const bool scroll_active = g_panel_visible && pointer_hit && !g_browser_panel_positioning &&
                               !g_browser_pointer_drag_captured && std::isfinite(raw_scroll) &&
                               raw_scroll_magnitude > kScrollDeadzone;
    if (scroll_active)
    {
        const float normalized_magnitude =
            (raw_scroll_magnitude - kScrollDeadzone) / (1.0f - kScrollDeadzone);
        const float normalized_scroll = std::copysign(normalized_magnitude, raw_scroll);
        const float delta = normalized_scroll * static_cast<float>(input_dt * kScrollRate);
        // The VR panel redraw is capped, but controller input is sampled every app
        // frame. Accumulate only until the next ImGui frame so a redraw hitch cannot
        // leave a long queue of stale wheel events that keeps scrolling after release.
        g_pending_scroll_delta = std::clamp(g_pending_scroll_delta + delta, -1.5f, 1.5f);
    }
    else
    {
        // Releasing the stick (or moving the ray off the panel) cancels any pending
        // wheel motion immediately instead of replaying it on the next panel redraw.
        g_pending_scroll_delta = 0.0f;
    }

    // Log engage/release edges. This is also useful for diagnosing a controller
    // whose reported axis fails to return to neutral after release.
    if (scroll_active != g_thumbstick_scroll_active ||
        (scroll_active && g_thumbstick_scroll_left_hand != g_active_left_hand))
    {
        app_log("vr_ui", "Thumbstick scroll %s (%s hand, axis=%.2f)",
                scroll_active ? "started" : "stopped",
                g_active_left_hand ? "left" : "right",
                raw_scroll);
    }
    g_thumbstick_scroll_active = scroll_active;
    g_thumbstick_scroll_left_hand = g_active_left_hand;

    vr_session_set_panel(g_panel_visible, g_panel_position, g_panel_orientation,
                         kPanelWidthM, kPanelHeightM);
    if (!g_panel_visible)
    {

        ImGui::SetCurrentContext(previous);
        return; // hidden means no ImGui panel redraw and no quad composition layer
    }

    const auto frame_start = std::chrono::steady_clock::now();
    const bool first_render = g_last_render == std::chrono::steady_clock::time_point{};
    if (!first_render && frame_start - g_last_render < g_min_redraw_interval)
    {

        ImGui::SetCurrentContext(previous);
        return;
    }

    double dt = first_render ? 1.0 / 60.0
                             : std::chrono::duration<double>(frame_start - g_last_render).count();
    if (dt < 0.001) dt = 0.001;
    if (dt > 0.25) dt = 0.25;
    io.DeltaTime = static_cast<float>(dt);
    io.DisplaySize = ImVec2(static_cast<float>(kPanelWidthPx), static_cast<float>(kPanelHeightPx));
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    if (std::fabs(g_pending_scroll_delta) > 0.0001f)
    {
        io.AddMouseWheelEvent(0.0f, g_pending_scroll_delta);
    }
    g_pending_scroll_delta = 0.0f;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    ui_vr_panel_draw(static_cast<float>(kPanelWidthPx), static_cast<float>(kPanelHeightPx));
    if (ui_vr_panel_consume_play_request())
    {
        g_panel_visible = false;
        // The Play click is an explicit user decision; resume_video_after_hidden_menu sees
        // the changed media revision and will not override or duplicate that command.
        resume_video_after_hidden_menu();
        vr_session_set_panel(false, g_panel_position, g_panel_orientation,
                             kPanelWidthM, kPanelHeightM);
        app_log("vr_ui", "Play selected; video resumed and VR panel hidden");
    }
    if (pointer_hit)
    {

        ImDrawList* foreground = ImGui::GetForegroundDrawList();
        const ImVec2 cursor(pointer_x, pointer_y);
        foreground->AddCircleFilled(cursor, 5.0f, IM_COL32(255, 255, 255, 230), 20);
        foreground->AddCircle(cursor, 10.0f, IM_COL32(18, 22, 30, 240), 24, 2.0f);
    }
    ImGui::Render();

    if (vr_session_panel_begin(kPanelWidthPx, kPanelHeightPx))
    {

        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        vr_session_panel_end();
        g_last_render = frame_start;
        if (!g_logged_active)
        {

            g_logged_active = true;
            app_log("vr_ui", "VR panel active: %dx%d px, %.2fx%.3f m at (%.2f, %.2f, %.2f)",
                    kPanelWidthPx, kPanelHeightPx, kPanelWidthM, kPanelHeightM,
                    g_panel_position[0], g_panel_position[1], g_panel_position[2]);
        }
    }

    ImGui::SetCurrentContext(previous);

    const auto now = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - frame_start).count();

    if (g_stat_window_start == std::chrono::steady_clock::time_point{})
    {

        g_stat_window_start = now;
    }
    ++g_stat_count;
    g_stat_sum_ms += elapsed_ms;
    g_stat_max_ms = std::max(g_stat_max_ms, elapsed_ms);
    if (now - g_stat_window_start >= std::chrono::seconds(5))
    {

        const double window_s = std::chrono::duration<double>(now - g_stat_window_start).count();
        app_log("vr_ui", "panel stats (5s): redraws=%d (%.1f Hz) CPU avg=%.2fms max=%.2fms",
                g_stat_count, g_stat_count / window_s, g_stat_sum_ms / g_stat_count, g_stat_max_ms);
        g_stat_count = 0;
        g_stat_sum_ms = 0.0;
        g_stat_max_ms = 0.0;
        g_stat_window_start = now;
    }
    if (elapsed_ms >= 8.0 && now - g_last_slow_log >= std::chrono::milliseconds(500))
    {

        app_log("vr_ui", "SLOW VR panel render %.2fms", elapsed_ms);
        g_last_slow_log = now;
    }
}

void vr_ui_shutdown(void)
{

    resume_video_after_hidden_menu();
    g_visibility_initialized = false;
    g_session_was_running = false;
    g_panel_pose_initialized = false;
    end_browser_panel_positioning();
    g_active_pose_is_browser = false;
    g_menu_panel_pose_saved = false;
    g_browser_panel_pose_saved = false;

    if (!g_context)
    {

        return;
    }

    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGuiContext* context = g_context;
    g_context = nullptr;
    g_pointer_filter_initialized = false;
    g_pointer_hand_initialized = false;
    g_thumbstick_scroll_active = false;
    g_pending_scroll_delta = 0.0f;
    end_video_view_drag();
    ImGui::SetCurrentContext(context);
    ImGui_ImplOpenGL3_Shutdown();
    ImGui::DestroyContext(context);
    ImGui::SetCurrentContext(previous == context ? nullptr : previous);
}