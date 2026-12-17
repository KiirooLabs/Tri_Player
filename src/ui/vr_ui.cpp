/*
 * Tri_Player - Floating VR interface and controller interaction.
 *
 * Renders independent ImGui contexts on dedicated OpenXR quad layers and manages
 * VR panel visibility, placement, controller pointing/input, and the VR-side
 * Browser, keyboard, and video-view interaction.
 *
 * BROWSER PANEL RESIZE GRIPS
 * ------------------------
 * The Browser panel has controller-operated grips at both lower corners. Dragging
 * a grip scales the physical quad and logical Browser layout up to eight times baseline
 * in 12.5-percent increments. The framebuffer and browser capture remain capped at four
 * times baseline. Controller hit testing uses the expanded logical canvas dimensions.
 *
 * MANUAL DEVICE CONTROL
 * ---------------------
 * Steam Frame selection uses left D-pad Left or right X; Oculus Touch compatibility uses
 * left X or right A because those are the buttons exposed by that controller profile.
 * The selected controller owns device output until manual mode is deselected; grip gates
 * movement while the blue cylinder remains visible. Wrist yaw and pitch drive PowerShot,
 * wrist twist drives PowerBlow, and vertical hand travel moves the cylinder and Keon.
 * Device I/O remains owned by the device worker threads.
 *
 * Notes:
 * - Rendering uses the application's OpenGL context and must follow the
 *   documented per-frame order relative to the desktop ImGui context.
 * - OpenXR session and swapchain ownership remain in vr_session.cpp.
 */
#include "ui/vr_ui.h"

#include "core/log.h"
#include "media/vr_session.h"
#include "media/vr_preview.h"
#include "media/media_player.h"
#include "media/image_viewer.h"
#include "media/manga_scene_renderer.h"
#include "media/video_format.h"
#include "ui/ui_desktop.h"
#include "browser/browser_view.h"
#include "browser/vr_keyboard_layout.h"
#include "app/script_playback.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powershot/powershot_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "net/live_input.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"

namespace
{

constexpr int kPanelWidthPx = 1600;
constexpr int kPanelHeightPx = 1000;
constexpr float kPanelWidthM = 1.70f;
constexpr float kPanelHeightM = 1.0625f;
constexpr int kKeyboardWidthPx = browser_vr_keyboard_layout::canvas_width_px;
constexpr int kKeyboardHeightPx = browser_vr_keyboard_layout::canvas_height_px;
constexpr float kKeyboardWidthM = browser_vr_keyboard_layout::world_width_m;
constexpr float kKeyboardHeightM = browser_vr_keyboard_layout::world_height_m;

float g_panel_position[3] = {0.0f, 0.10f, -1.5f};
float g_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool g_panel_pose_initialized = false;

bool g_visibility_initialized = false;
bool g_session_was_running = false;
bool g_auto_paused_video = false;
uint64_t g_auto_pause_revision = 0;

std::chrono::microseconds g_min_redraw_interval(16667);

int g_stat_count = 0;
double g_stat_sum_ms = 0.0;
double g_stat_max_ms = 0.0;
std::chrono::steady_clock::time_point g_stat_window_start = {};

ImGuiContext* g_context = nullptr;
ImGuiContext* g_keyboard_context = nullptr;
bool g_failed = false;
bool g_env_checked = false;
bool g_enabled = true;
bool g_logged_active = false;
bool g_panel_visible = false;
bool g_active_left_hand = false;
bool g_previous_left_trigger = false;
bool g_previous_right_trigger = false;
bool g_last_mouse_down = false;
bool g_last_keyboard_mouse_down = false;
bool g_previous_keyboard_active = false;

bool g_browser_pointer_drag_captured = false;
bool g_browser_pointer_drag_moved = false;
int g_browser_pointer_drag_hand = -1;
float g_browser_pointer_drag_x = 0.0f;
float g_browser_pointer_drag_y = 0.0f;
float g_browser_pointer_drag_start_x = 0.0f;
float g_browser_pointer_drag_start_y = 0.0f;
bool g_pointer_filter_initialized = false;
bool g_pointer_hand_initialized = false;
bool g_last_pointer_left_hand = false;
bool g_thumbstick_scroll_active = false;
bool g_thumbstick_scroll_left_hand = false;
float g_pending_scroll_delta = 0.0f;
float g_smoothed_pointer_x = 0.0f;
float g_smoothed_pointer_y = 0.0f;
float g_last_raw_pointer_x = 0.0f;
float g_last_raw_pointer_y = 0.0f;
bool g_pointer_fast_motion_was_active = false;
bool g_pointer_catchup_active = false;
std::chrono::steady_clock::time_point g_last_input_poll = {};
std::chrono::steady_clock::time_point g_last_render = {};
std::chrono::steady_clock::time_point g_last_slow_log = {};

float g_video_view_yaw = 0.0f;
float g_video_view_pitch = 0.0f;
float g_video_view_fov = 90.0f;
float g_flat_image_zoom_scale = 1.0f;
float g_flat_perspective_world_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool g_flat_perspective_world_orientation_valid = false;
bool g_flat_perspective_video_was_loaded = false;
bool g_flat_perspective_image_was_loaded = false;
char g_flat_perspective_last_file_name[260] = {};
std::filesystem::path g_flat_perspective_last_image_path;
bool g_video_view_dragging = false;
int g_video_view_drag_hand = -1;
bool g_suppress_panel_trigger_until_release = false;
float g_last_drag_yaw = 0.0f;
float g_last_drag_pitch = 0.0f;
bool g_video_view_drag_head_relative = false;

int g_manual_selected_hand = -1;
bool g_manual_previous_toggle[2] = {false, false};
bool g_manual_engaged = false;
bool g_manual_blocked = false;
bool g_manual_cylinder_initialized = false;
float g_manual_reference_position[3] = {};
float g_manual_reference_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_manual_smoothed_keon_delta = 0.0f;
float g_manual_last_raw_keon_delta = 0.0f;
std::chrono::steady_clock::time_point g_manual_last_pose_update = {};
int g_manual_keon_base_position = 50;
int g_manual_last_keon_position = -1;
int g_manual_fast_motion_direction = 0;
int g_manual_fast_endpoint = -1;
std::chrono::steady_clock::time_point g_manual_fast_motion_until = {};
int g_manual_last_powershot_motor1 = -1;
int g_manual_last_powershot_motor2 = -1;
int g_manual_last_powerblow_position = -1;
std::chrono::steady_clock::time_point g_manual_last_powershot_update = {};
std::chrono::steady_clock::time_point g_manual_last_powerblow_update = {};

bool g_browser_panel_positioning = false;
int g_browser_panel_positioning_hand = -1;
float g_browser_positioning_depth_m = 1.8f;
float g_browser_positioning_anchor_local[2] = {};

constexpr float kBrowserResolutionMinScale = 1.0f;
constexpr float kBrowserPanelMaxScale = 8.0f;
constexpr float kBrowserFramebufferMaxScale = 4.0f;
constexpr float kBrowserResolutionStep = 0.125f;
constexpr float kBrowserResolutionDragDistanceMeters = 0.12f;
constexpr float kBrowserPointerDragActivationDistanceMeters = 0.025f;
constexpr float kBrowserResolutionHandleRadius = 58.0f;
float g_browser_resolution_scale = 1.0f;
bool g_browser_resolution_dragging = false;
int g_browser_resolution_drag_hand = -1;
int g_browser_resolution_drag_corner = 0;
float g_browser_resolution_drag_start_local_x = 0.0f;
float g_browser_resolution_drag_start_local_y = 0.0f;
float g_browser_resolution_drag_start_scale = 1.0f;
int g_browser_resolution_hover_corner = 0;

bool g_active_pose_is_browser = false;
bool g_menu_panel_pose_saved = false;
bool g_browser_panel_pose_saved = false;
float g_menu_panel_position[3] = {};
float g_menu_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_browser_panel_position[3] = {};
float g_browser_panel_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
bool g_keyboard_pose_initialized = false;
float g_keyboard_position[3] = {0.0f, -0.20f, -1.42f};
float g_keyboard_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_keyboard_zoom_depth_m = 1.8f;
bool g_keyboard_panel_positioning = false;
int g_keyboard_panel_positioning_hand = -1;
float g_keyboard_positioning_depth_m = 1.8f;
float g_keyboard_positioning_anchor_local[2] = {};
bool g_drag_head_reference_valid = false;
float g_drag_head_inverse_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};

float panel_world_scale()
{

    if (!g_active_pose_is_browser)
        return 1.0f;

    return g_browser_resolution_scale;
}

float panel_canvas_scale()
{

    return g_active_pose_is_browser ? g_browser_resolution_scale : 1.0f;
}

float panel_world_width_m()
{

    return kPanelWidthM * panel_world_scale();
}

float panel_world_height_m()
{

    return kPanelHeightM * panel_world_scale();
}

float panel_canvas_width_px()
{

    return static_cast<float>(kPanelWidthPx) * panel_canvas_scale();
}

float panel_canvas_height_px()
{

    return static_cast<float>(kPanelHeightPx) * panel_canvas_scale();
}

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
void ensure_panel_pose_near_head(void);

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

    orientation[0] = cy * sp;
    orientation[1] = sy * cp;
    orientation[2] = -sy * sp;
    orientation[3] = cy * cp;
}

bool browser_panel_position_handle(float pixel_x, float pixel_y)
{

    const float right_margin = browser_view_vr_keyboard_active() ? 18.0f : 340.0f;
    return pixel_y >= 8.0f && pixel_y <= 88.0f &&
           pixel_x >= 18.0f && pixel_x < panel_canvas_width_px() - right_margin;
}

int browser_resolution_handle(float pixel_x, float pixel_y)
{

    const float handle_y = panel_canvas_height_px() - 50.0f;
    const float left_dx = pixel_x - 50.0f;
    const float right_dx = pixel_x - (panel_canvas_width_px() - 50.0f);
    const float dy = pixel_y - handle_y;
    const float radius_squared = kBrowserResolutionHandleRadius * kBrowserResolutionHandleRadius;

    if (left_dx * left_dx + dy * dy <= radius_squared)
        return -1;
    if (right_dx * right_dx + dy * dy <= radius_squared)
        return 1;
    return 0;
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

    g_browser_positioning_depth_m = std::clamp(
        ray_plane_depth > 0.25f ? ray_plane_depth : euclidean_depth, 0.65f, 4.0f);

    g_browser_positioning_anchor_local[0] =
        (pixel_x / panel_canvas_width_px() - 0.5f) * panel_world_width_m();
    g_browser_positioning_anchor_local[1] =
        (0.5f - pixel_y / panel_canvas_height_px()) * panel_world_height_m();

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
    bool have_saved_pose = browser_page_active ? g_browser_panel_pose_saved : g_menu_panel_pose_saved;

    if (browser_page_active && !have_saved_pose && g_menu_panel_pose_saved)
    {

        std::memcpy(g_browser_panel_position, g_menu_panel_position, sizeof(g_browser_panel_position));
        std::memcpy(g_browser_panel_orientation, g_menu_panel_orientation, sizeof(g_browser_panel_orientation));
        g_browser_panel_pose_saved = true;
        have_saved_pose = true;
        app_log("vr_ui", "Initial Browser panel inherited Main Menu world-space placement");
    }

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

        g_panel_pose_initialized = false;
    }

    app_log("vr_ui", "Active spatial surface changed to %s (independent pose)",
            browser_page_active ? "Browser" : "VR menu/video controls");
}

float keyboard_world_scale()
{

    return 1.0f;
}

float keyboard_canvas_width_px()
{

    return static_cast<float>(kKeyboardWidthPx) * keyboard_world_scale();
}

float keyboard_canvas_height_px()
{

    return static_cast<float>(kKeyboardHeightPx) * keyboard_world_scale();
}

float keyboard_world_width_m()
{

    return kKeyboardWidthM * keyboard_world_scale();
}

float keyboard_world_height_m()
{

    return kKeyboardHeightM * keyboard_world_scale();
}

void initialize_keyboard_panel_pose(void)
{

    if (g_keyboard_pose_initialized)
        return;

    if (!g_panel_pose_initialized)
        ensure_panel_pose_near_head();

    const float local_offset[3] = {0.0f, -0.28f, 0.25f};
    float world_offset[3] = {};
    rotate_vector(g_panel_orientation, local_offset, world_offset);
    for (int axis = 0; axis < 3; ++axis)
        g_keyboard_position[axis] = g_panel_position[axis] + world_offset[axis];
    std::memcpy(g_keyboard_orientation, g_panel_orientation, sizeof(g_keyboard_orientation));

    float head_position[3] = {};
    float head_orientation[4] = {};
    if (vr_session_get_head_pose(head_position, head_orientation))
    {

        const float offset[3] = {
            g_keyboard_position[0] - head_position[0],
            g_keyboard_position[1] - head_position[1],
            g_keyboard_position[2] - head_position[2]
        };
        g_keyboard_zoom_depth_m = std::clamp(std::sqrt(dot3(offset, offset)), 0.65f, 4.0f);
    }
    g_keyboard_pose_initialized = true;
    app_log("vr_ui", "Independent VR keyboard quad initialized");
}

void begin_keyboard_panel_positioning(int hand_index, const VrControllerInputState& hand,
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

    const float to_keyboard[3] = {
        g_keyboard_position[0] - hand.aim_position[0],
        g_keyboard_position[1] - hand.aim_position[1],
        g_keyboard_position[2] - hand.aim_position[2]
    };
    const float local_normal[3] = {0.0f, 0.0f, 1.0f};
    float keyboard_normal[3] = {};
    rotate_vector(g_keyboard_orientation, local_normal, keyboard_normal);
    const float denominator = dot3(ray_direction, keyboard_normal);
    const float plane_depth = std::fabs(denominator) > 0.0001f
        ? dot3(to_keyboard, keyboard_normal) / denominator : 0.0f;
    const float distance = std::sqrt(dot3(to_keyboard, to_keyboard));
    g_keyboard_positioning_depth_m = std::clamp(plane_depth > 0.25f ? plane_depth : distance,
                                                0.65f, 4.0f);
    g_keyboard_positioning_anchor_local[0] =
        (pixel_x / keyboard_canvas_width_px() - 0.5f) * keyboard_world_width_m();
    g_keyboard_positioning_anchor_local[1] =
        (0.5f - pixel_y / keyboard_canvas_height_px()) * keyboard_world_height_m();
    g_keyboard_panel_positioning = true;
    g_keyboard_panel_positioning_hand = hand_index;
    app_log("vr_ui", "Keyboard grab started (%s controller)", hand_index == 0 ? "left" : "right");
}

void end_keyboard_panel_positioning(void)
{

    if (g_keyboard_panel_positioning)
        app_log("vr_ui", "Keyboard grab released");
    g_keyboard_panel_positioning = false;
    g_keyboard_panel_positioning_hand = -1;
}

void update_keyboard_panel_positioning(const VrSessionInputState& input, double input_dt)
{

    if (!g_keyboard_panel_positioning || g_keyboard_panel_positioning_hand < 0 ||
        g_keyboard_panel_positioning_hand > 1)
        return;

    const VrControllerInputState& hand =
        g_keyboard_panel_positioning_hand == 0 ? input.left : input.right;
    if (!hand.trigger_down || !hand.aim_pose_valid)
        return;

    const float raw_depth = strongest_thumbstick_y(input);
    constexpr float kDepthDeadzone = 0.20f;
    if (std::fabs(raw_depth) > kDepthDeadzone)
    {

        const float magnitude = (std::fabs(raw_depth) - kDepthDeadzone) / (1.0f - kDepthDeadzone);
        const float normalized_depth = std::copysign(magnitude, raw_depth);
        g_keyboard_positioning_depth_m = std::clamp(
            g_keyboard_positioning_depth_m - normalized_depth * static_cast<float>(input_dt * 0.90),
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
        hand.aim_position[0] + ray_direction[0] * g_keyboard_positioning_depth_m,
        hand.aim_position[1] + ray_direction[1] * g_keyboard_positioning_depth_m,
        hand.aim_position[2] + ray_direction[2] * g_keyboard_positioning_depth_m
    };
    float head_position[3] = {};
    float head_orientation[4] = {};
    if (!vr_session_get_head_pose(head_position, head_orientation))
        return;

    for (int pass = 0; pass < 4; ++pass)
    {

        float world_anchor_offset[3] = {};
        const float local_anchor[3] = {
            g_keyboard_positioning_anchor_local[0],
            g_keyboard_positioning_anchor_local[1], 0.0f
        };
        rotate_vector(g_keyboard_orientation, local_anchor, world_anchor_offset);
        for (int axis = 0; axis < 3; ++axis)
            g_keyboard_position[axis] = ray_anchor[axis] - world_anchor_offset[axis];
        make_panel_face_viewer(g_keyboard_position, head_position, g_keyboard_orientation);
    }
}

void update_keyboard_panel_zoom(const VrSessionInputState& input, double input_dt)
{

    if (!browser_view_vr_keyboard_active() || g_keyboard_panel_positioning)
        return;

    const float raw_depth = strongest_thumbstick_y(input);
    constexpr float kDepthDeadzone = 0.20f;
    if (std::fabs(raw_depth) <= kDepthDeadzone)
        return;

    float head_position[3] = {};
    float head_orientation[4] = {};
    if (!vr_session_get_head_pose(head_position, head_orientation))
        return;

    const float offset[3] = {
        g_keyboard_position[0] - head_position[0],
        g_keyboard_position[1] - head_position[1],
        g_keyboard_position[2] - head_position[2]
    };
    const float distance = std::sqrt(dot3(offset, offset));
    if (distance < 0.0001f)
        return;

    const float magnitude = (std::fabs(raw_depth) - kDepthDeadzone) / (1.0f - kDepthDeadzone);
    const float normalized_depth = std::copysign(magnitude, raw_depth);
    g_keyboard_zoom_depth_m = std::clamp(
        distance - normalized_depth * static_cast<float>(input_dt * 0.90), 0.65f, 4.0f);

    const float inverse_distance = 1.0f / distance;
    for (int axis = 0; axis < 3; ++axis)
        g_keyboard_position[axis] = head_position[axis] + offset[axis] * inverse_distance * g_keyboard_zoom_depth_m;
    make_panel_face_viewer(g_keyboard_position, head_position, g_keyboard_orientation);
}

bool keyboard_grab_bar_hit(float pixel_x, float pixel_y)
{

    const float scale = keyboard_world_scale();
    return pixel_x >= keyboard_canvas_width_px() * 0.40f &&
           pixel_x <= keyboard_canvas_width_px() * 0.60f &&
           pixel_y >= keyboard_canvas_height_px() - 48.0f * scale;
}


bool ray_to_panel(const VrControllerInputState& hand, float* pixel_x, float* pixel_y,
                  bool clamp_to_panel_bounds = false, bool allow_outside_panel = false)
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
    const float panel_width_m = panel_world_width_m();
    const float panel_height_m = panel_world_height_m();
    const float maximum_ray_distance = g_active_pose_is_browser
        ? 5.0f + 0.5f * std::sqrt(panel_width_m * panel_width_m + panel_height_m * panel_height_m)
        : 5.0f;

    if (distance <= 0.0f || distance > maximum_ray_distance)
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
    if (!clamp_to_panel_bounds && !allow_outside_panel &&
        (std::fabs(local_hit[0]) > panel_width_m * 0.5f ||
         std::fabs(local_hit[1]) > panel_height_m * 0.5f))
    {
        return false;
    }

    const float local_x = clamp_to_panel_bounds
        ? std::clamp(local_hit[0], -panel_width_m * 0.5f, panel_width_m * 0.5f)
        : local_hit[0];
    const float local_y = clamp_to_panel_bounds
        ? std::clamp(local_hit[1], -panel_height_m * 0.5f, panel_height_m * 0.5f)
        : local_hit[1];
    *pixel_x = (local_x / panel_width_m + 0.5f) * panel_canvas_width_px();
    *pixel_y = (0.5f - local_y / panel_height_m) * panel_canvas_height_px();
    return true;
}

bool ray_to_keyboard_panel(const VrControllerInputState& hand, float* pixel_x, float* pixel_y)
{

    if (!hand.aim_pose_valid || !pixel_x || !pixel_y || !g_keyboard_pose_initialized)
        return false;

    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    const float local_normal[3] = {0.0f, 0.0f, 1.0f};
    float ray_direction[3] = {};
    float keyboard_normal[3] = {};
    rotate_vector(hand.aim_orientation, local_forward, ray_direction);
    rotate_vector(g_keyboard_orientation, local_normal, keyboard_normal);
    const float denominator = dot3(ray_direction, keyboard_normal);
    if (denominator >= -0.0001f)
        return false;

    const float to_keyboard[3] = {
        g_keyboard_position[0] - hand.aim_position[0],
        g_keyboard_position[1] - hand.aim_position[1],
        g_keyboard_position[2] - hand.aim_position[2]
    };
    const float distance = dot3(to_keyboard, keyboard_normal) / denominator;
    const float width_m = keyboard_world_width_m();
    const float height_m = keyboard_world_height_m();
    const float maximum_distance = 5.0f + 0.5f * std::sqrt(width_m * width_m + height_m * height_m);
    if (distance <= 0.0f || distance > maximum_distance)
        return false;

    const float world_hit[3] = {
        hand.aim_position[0] + ray_direction[0] * distance,
        hand.aim_position[1] + ray_direction[1] * distance,
        hand.aim_position[2] + ray_direction[2] * distance
    };
    const float world_offset[3] = {
        world_hit[0] - g_keyboard_position[0],
        world_hit[1] - g_keyboard_position[1],
        world_hit[2] - g_keyboard_position[2]
    };
    const float inverse_orientation[4] = {
        -g_keyboard_orientation[0], -g_keyboard_orientation[1],
        -g_keyboard_orientation[2], g_keyboard_orientation[3]
    };
    float local_hit[3] = {};
    rotate_vector(inverse_orientation, world_offset, local_hit);
    if (std::fabs(local_hit[0]) > width_m * 0.5f ||
        std::fabs(local_hit[1]) > height_m * 0.5f)
        return false;

    *pixel_x = (local_hit[0] / width_m + 0.5f) * keyboard_canvas_width_px();
    *pixel_y = (0.5f - local_hit[1] / height_m) * keyboard_canvas_height_px();
    return true;
}

void end_browser_resolution_resize(void)
{

    if (g_browser_resolution_dragging)
    {

        app_log("vr_ui", "Browser panel resize ended at %.2fx", g_browser_resolution_scale);
        g_suppress_panel_trigger_until_release = true;
        g_pointer_filter_initialized = false;
        g_pointer_fast_motion_was_active = false;
        g_pointer_catchup_active = false;
    }
    g_browser_resolution_dragging = false;
    g_browser_resolution_drag_hand = -1;
    g_browser_resolution_drag_corner = 0;
}

void draw_browser_resolution_handles(void)
{

    if (g_browser_resolution_hover_corner == 0 && !g_browser_resolution_dragging)
        return;

    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 left_center(50.0f, panel_canvas_height_px() - 50.0f);
    const ImVec2 right_center(panel_canvas_width_px() - 50.0f,
                              panel_canvas_height_px() - 50.0f);

    const bool left_active = g_browser_resolution_hover_corner == -1 ||
        (g_browser_resolution_dragging && g_browser_resolution_drag_corner == -1);
    const bool right_active = g_browser_resolution_hover_corner == 1 ||
        (g_browser_resolution_dragging && g_browser_resolution_drag_corner == 1);

    if (left_active)
    {

        draw->AddCircleFilled(left_center, 34.0f, IM_COL32(35, 135, 255, 78), 32);
        draw->AddCircle(left_center, 34.0f, IM_COL32(105, 190, 255, 225), 32, 2.5f);
        draw->AddCircleFilled(left_center, 5.0f, IM_COL32(170, 220, 255, 235), 16);
    }
    if (right_active)
    {

        draw->AddCircleFilled(right_center, 34.0f, IM_COL32(35, 135, 255, 78), 32);
        draw->AddCircle(right_center, 34.0f, IM_COL32(105, 190, 255, 225), 32, 2.5f);
        draw->AddCircleFilled(right_center, 5.0f, IM_COL32(170, 220, 255, 235), 16);
    }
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

void make_level_yaw_pitch_orientation(const float source[4], float result[4])
{

    float normalized[4] = {source[0], source[1], source[2], source[3]};
    normalize_quaternion(normalized);

    const float local_forward[3] = {0.0f, 0.0f, -1.0f};
    float forward[3] = {};
    rotate_vector(normalized, local_forward, forward);
    const float horizontal = std::sqrt(forward[0] * forward[0] + forward[2] * forward[2]);

    const float yaw = std::atan2(-forward[0], -forward[2]);
    const float pitch = std::atan2(forward[1], std::max(horizontal, 0.0001f));

    const float sy = std::sin(yaw * 0.5f);
    const float cy = std::cos(yaw * 0.5f);
    const float sp = std::sin(pitch * 0.5f);
    const float cp = std::cos(pitch * 0.5f);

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

    float yaw_rotation[4] = {};
    float pitch_rotation[4] = {};
    quaternion_from_axis_angle(0.0f, 1.0f, 0.0f, yaw_delta, yaw_rotation);
    quaternion_from_axis_angle(1.0f, 0.0f, 0.0f, -pitch_delta, pitch_rotation);
    float view_delta[4] = {};
    quaternion_multiply(pitch_rotation, yaw_rotation, view_delta);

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

    make_level_yaw_pitch_orientation(head_orientation, g_flat_perspective_world_orientation);
    g_flat_perspective_world_orientation_valid = true;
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

    constexpr float kSpawnDistanceM = 1.8f;
    constexpr float kBelowLookPointM = 0.18f;
    constexpr float kAdditionalDropPerUpwardLook = 0.45f;
    constexpr float kMaximumAdditionalDropM = 0.30f;
    const float additional_upward_look_drop = std::min(
        std::max(0.0f, forward[1]) * kAdditionalDropPerUpwardLook,
        kMaximumAdditionalDropM);
    g_panel_position[0] = head_position[0] + forward[0] * kSpawnDistanceM;
    g_panel_position[1] = head_position[1] + forward[1] * kSpawnDistanceM -
                          kBelowLookPointM - additional_upward_look_drop;
    g_panel_position[2] = head_position[2] + forward[2] * kSpawnDistanceM;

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
    io.IniFilename = nullptr;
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

bool create_keyboard_context(void)
{

    ImGuiContext* previous = ImGui::GetCurrentContext();
    g_keyboard_context = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_keyboard_context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ui_apply_style();
    const bool ok = ImGui_ImplOpenGL3_Init("#version 130");
    if (!ok)
    {

        ImGui::DestroyContext(g_keyboard_context);
        g_keyboard_context = nullptr;
    }
    ImGui::SetCurrentContext(previous);
    return ok;
}

void manual_control_set_enabled(bool enabled)
{

    if (enabled)
    {

        script_playback_set_manual_control_active(true);
        live_input::set_manual_override_active(true);
        keon2_script_suspend();
        if (powershot_is_connected())
        {

            powershot_set_motors(0, 0);
        }
        if (powerblow_is_connected())
        {

            powerblow_set_keon_position(100);
        }
    }
    else
    {

        script_playback_set_manual_control_active(false);
        live_input::set_manual_override_active(false);
    }
}

void manual_control_show_idle_cylinder(const VrControllerInputState& hand)
{

    if (g_manual_cylinder_initialized) return;

    const float* position = hand.grip_pose_valid ? hand.grip_position :
                            hand.aim_pose_valid ? hand.aim_position : nullptr;
    if (!position) return;

    const float orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    vr_session_set_manual_control_cylinder(true, position, orientation);
    g_manual_cylinder_initialized = true;
}

void manual_control_release(void)
{

    g_manual_smoothed_keon_delta = 0.0f;
    g_manual_last_raw_keon_delta = 0.0f;
    g_manual_last_pose_update = {};
    g_manual_fast_motion_direction = 0;
    g_manual_fast_endpoint = -1;
    g_manual_fast_motion_until = {};
    if (!g_manual_engaged)
    {

        return;
    }

    keon2_manual_stop();
    if (!live_input::is_active())
    {

        Keon2Stats keon_stats = {};
        keon2_get_stats(&keon_stats);
        if (keon_stats.connected && keon_stats.enabled)
        {

            int hold_position = keon2_get_last_position();
            if (hold_position < 0) hold_position = g_manual_last_keon_position;
            if (hold_position >= 0)
            {

                keon2_move(hold_position, keon2_speed_byte(1, 60));
            }
        }
        if (powershot_is_connected())
        {

            powershot_set_motors(0, 0);
        }
        if (powerblow_is_connected())
        {

            powerblow_set_keon_position(100);
        }
    }

    g_manual_engaged = false;
    g_manual_last_keon_position = -1;
    g_manual_last_powershot_motor1 = -1;
    g_manual_last_powershot_motor2 = -1;
    g_manual_last_powerblow_position = -1;
    g_manual_last_powershot_update = {};
    g_manual_last_powerblow_update = {};
}

void manual_control_begin(const VrControllerInputState& hand)
{

    if (!hand.grip_pose_valid) return;
    if (live_input::is_active() || script_playback_live_input_active())
    {

        if (!g_manual_blocked)
        {

            app_log("vr_ui", "VR manual control not engaged because another live-input source owns the devices");
        }
        g_manual_blocked = true;
        return;
    }

    std::copy(hand.grip_position, hand.grip_position + 3, g_manual_reference_position);
    std::copy(hand.grip_orientation, hand.grip_orientation + 4, g_manual_reference_orientation);
    normalize_quaternion(g_manual_reference_orientation);
    g_manual_smoothed_keon_delta = 0.0f;
    g_manual_last_raw_keon_delta = 0.0f;
    g_manual_last_pose_update = std::chrono::steady_clock::now();
    g_manual_fast_motion_direction = 0;
    g_manual_fast_endpoint = -1;
    g_manual_fast_motion_until = {};

    const int last_position = keon2_get_last_position();
    g_manual_keon_base_position = std::clamp(last_position >= 0 ? last_position : 50, 0, 100);
    g_manual_last_keon_position = -1;
    g_manual_last_powershot_motor1 = -1;
    g_manual_last_powershot_motor2 = -1;
    g_manual_last_powerblow_position = -1;
    g_manual_last_powershot_update = {};
    g_manual_last_powerblow_update = {};

    keon2_clock(0, 0);
    keon2_manual_start();
    g_manual_engaged = true;
    app_log("vr_ui", "VR manual control engaged from %s controller at Keon position %d",
            g_manual_selected_hand == 0 ? "left" : "right", g_manual_keon_base_position);
}

float manual_control_angle_level(float angle_degrees)
{

    constexpr float kDeadZoneDegrees = 3.0f;
    constexpr float kFullScaleDegrees = 35.0f;
    const float magnitude = std::fabs(angle_degrees);
    if (magnitude <= kDeadZoneDegrees) return 0.0f;
    return std::clamp((magnitude - kDeadZoneDegrees) /
                      (kFullScaleDegrees - kDeadZoneDegrees), 0.0f, 1.0f) * 100.0f;
}

void manual_control_update(const VrSessionInputState& input)
{

    const VrControllerInputState* hands[] = {&input.left, &input.right};
    for (int hand = 0; hand < 2; ++hand)
    {

        const bool toggle_down = hands[hand]->manual_toggle_down;
        if (toggle_down && !g_manual_previous_toggle[hand])
        {

            if (g_manual_selected_hand == hand)
            {

                manual_control_release();
                manual_control_set_enabled(false);
                g_manual_blocked = false;
                g_manual_selected_hand = -1;
                g_manual_cylinder_initialized = false;
                app_log("vr_ui", "VR manual control deselected");
            }
            else
            {

                manual_control_release();
                g_manual_blocked = false;
                g_manual_selected_hand = hand;
                manual_control_set_enabled(true);
                g_manual_cylinder_initialized = false;
                app_log("vr_ui", "VR manual control selected on %s controller; hold grip to engage",
                        hand == 0 ? "left" : "right");
            }
        }
        g_manual_previous_toggle[hand] = toggle_down;
    }

    vr_session_set_manual_control_hand(g_manual_selected_hand);

    if (g_manual_selected_hand < 0)
    {

        vr_session_set_manual_control_scene_active(false);
        vr_session_set_manual_control_cylinder(false, nullptr, nullptr);
        return;
    }

    vr_session_set_manual_control_scene_active(true);
    const VrControllerInputState& hand = *hands[g_manual_selected_hand];
    manual_control_show_idle_cylinder(hand);
    if (!hand.grip_down)
    {

        manual_control_release();
        g_manual_blocked = false;
        return;
    }
    if (!hand.grip_pose_valid || g_manual_blocked)
    {

        manual_control_release();
        return;
    }

    if (!g_manual_engaged)
    {

        manual_control_begin(hand);
        if (!g_manual_engaged)
        {

            return;
        }
    }

    if (live_input::is_active())
    {

        manual_control_release();
        g_manual_blocked = true;
        return;
    }

    constexpr float kKeonTravelLimit = 0.0762f;
    const float raw_keon_delta = std::clamp(
        hand.grip_position[1] - g_manual_reference_position[1],
        -kKeonTravelLimit, kKeonTravelLimit);
    const auto now = std::chrono::steady_clock::now();
    const float pose_delta_seconds = static_cast<float>(std::clamp(
        std::chrono::duration<double>(now - g_manual_last_pose_update).count(),
        0.001, 0.05));
    const float raw_keon_step = raw_keon_delta - g_manual_last_raw_keon_delta;
    const float raw_keon_speed = std::fabs(raw_keon_step) / pose_delta_seconds;
    g_manual_last_raw_keon_delta = raw_keon_delta;
    g_manual_last_pose_update = now;

    const float keon_filter_error = raw_keon_delta - g_manual_smoothed_keon_delta;
    if (raw_keon_delta >= kKeonTravelLimit - 0.0001f)
    {

        g_manual_smoothed_keon_delta = kKeonTravelLimit;
    }
    else if (raw_keon_delta <= -kKeonTravelLimit + 0.0001f)
    {

        g_manual_smoothed_keon_delta = -kKeonTravelLimit;
    }
    else if (std::fabs(keon_filter_error) > 0.001f)
    {

        const float filter_time_constant = raw_keon_speed >= 0.20f ? 0.008f : 0.025f;
        const float filter_alpha = 1.0f - std::exp(-pose_delta_seconds / filter_time_constant);
        g_manual_smoothed_keon_delta += keon_filter_error * filter_alpha;
    }
    const float keon_vertical_delta = g_manual_smoothed_keon_delta;

    const float inverse_reference[4] = {
        -g_manual_reference_orientation[0],
        -g_manual_reference_orientation[1],
        -g_manual_reference_orientation[2],
        g_manual_reference_orientation[3]
    };
    float relative_orientation[4] = {};
    quaternion_multiply(inverse_reference, hand.grip_orientation, relative_orientation);
    normalize_quaternion(relative_orientation);

    float wrist_yaw_degrees = 0.0f;
    float wrist_pitch_degrees = 0.0f;
    get_orientation_aim_angles(relative_orientation, &wrist_yaw_degrees, &wrist_pitch_degrees);

    const float cylinder_position[3] = {
        g_manual_reference_position[0],
        g_manual_reference_position[1] + keon_vertical_delta,
        g_manual_reference_position[2]
    };
    constexpr float kDegreesToRadians = 0.01745329251994329577f;
    const float cylinder_yaw_half_angle = wrist_yaw_degrees * kDegreesToRadians * 0.5f;
    const float cylinder_orientation[4] = {
        0.0f,
        std::sin(cylinder_yaw_half_angle),
        0.0f,
        std::cos(cylinder_yaw_half_angle)
    };
    vr_session_set_manual_control_cylinder(true, cylinder_position, cylinder_orientation);

    const int keon_target = std::clamp(static_cast<int>(std::lround(
        ((keon_vertical_delta / kKeonTravelLimit) + 1.0f) * 50.0f)), 0, 100);
    const int raw_motion_direction = raw_keon_step > 0.0f ? 1 :
                                     raw_keon_step < 0.0f ? -1 : 0;
    if (raw_keon_speed >= 0.30f && std::fabs(raw_keon_step) >= 0.004f)
    {

        g_manual_fast_motion_direction = raw_motion_direction;
        g_manual_fast_motion_until = now + std::chrono::milliseconds(250);
    }

    const int fast_endpoint = keon_target >= 96 ? 100 :
                              keon_target <= 4 ? 0 : -1;
    const bool fast_motion_recent = now <= g_manual_fast_motion_until;
    const bool moving_toward_endpoint =
        (fast_endpoint == 100 && g_manual_fast_motion_direction > 0) ||
        (fast_endpoint == 0 && g_manual_fast_motion_direction < 0);

    if (g_manual_fast_endpoint >= 0 &&
        std::abs(keon_target - g_manual_fast_endpoint) > 4)
    {

        g_manual_fast_endpoint = -1;
    }

    if (fast_endpoint >= 0 && fast_motion_recent && moving_toward_endpoint)
    {

        if (g_manual_fast_endpoint != fast_endpoint)
        {

            keon2_manual_move_fast(fast_endpoint);
            g_manual_fast_endpoint = fast_endpoint;
        }
    }
    else if (g_manual_fast_endpoint < 0)
    {

        Keon2Stats keon_stats = {};
        keon2_get_stats(&keon_stats);
        if (keon_stats.connected && keon_stats.enabled)
        {

            keon2_manual_set_position(keon_target);
        }
    }
    g_manual_last_keon_position = keon_target;

    const int yaw_left_level = static_cast<int>(std::lround(
        manual_control_angle_level(std::max(-wrist_yaw_degrees, 0.0f))));
    const int yaw_right_level = static_cast<int>(std::lround(
        manual_control_angle_level(std::max(wrist_yaw_degrees, 0.0f))));
    const int pitch_level = static_cast<int>(std::lround(
        manual_control_angle_level(wrist_pitch_degrees)));
    const int motor1 = std::max(yaw_left_level, pitch_level);
    const int motor2 = std::max(yaw_right_level, pitch_level);
    if (powershot_is_connected() &&
        (motor1 != g_manual_last_powershot_motor1 || motor2 != g_manual_last_powershot_motor2) &&
        (g_manual_last_powershot_update == std::chrono::steady_clock::time_point{} ||
         now - g_manual_last_powershot_update >= std::chrono::milliseconds(40)))
    {

        powershot_set_motors(motor1, motor2);
        g_manual_last_powershot_motor1 = motor1;
        g_manual_last_powershot_motor2 = motor2;
        g_manual_last_powershot_update = now;
    }

    const float twist_length = std::sqrt(relative_orientation[2] * relative_orientation[2] +
                                         relative_orientation[3] * relative_orientation[3]);
    float twist_angle = 0.0f;
    if (twist_length > 0.00001f)
    {

        twist_angle = 2.0f * std::atan2(relative_orientation[2] / twist_length,
                                       relative_orientation[3] / twist_length);
    }
    constexpr float kMaxTwistRadians = 0.78539816339f;
    const int powerblow_position = std::clamp(100 - static_cast<int>(std::lround(
        std::clamp(std::fabs(twist_angle) / kMaxTwistRadians, 0.0f, 1.0f) * 100.0f)), 0, 100);
    if (powerblow_is_connected() &&
        powerblow_position != g_manual_last_powerblow_position &&
        (g_manual_last_powerblow_update == std::chrono::steady_clock::time_point{} ||
         now - g_manual_last_powerblow_update >= std::chrono::milliseconds(40)))
    {

        powerblow_set_keon_position(powerblow_position);
        g_manual_last_powerblow_position = powerblow_position;
        g_manual_last_powerblow_update = now;
    }
}

void render_keyboard_overlay(double delta_time, bool pointer_visible,
                             float pointer_x, float pointer_y, bool pointer_pressed)
{

    if (!g_keyboard_context || !browser_view_vr_keyboard_active())
        return;

    const float scale = keyboard_world_scale();
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_keyboard_context);
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = static_cast<float>(std::clamp(delta_time, 0.001, 0.25));
    io.DisplaySize = ImVec2(kKeyboardWidthPx * scale, kKeyboardHeightPx * scale);
    io.DisplayFramebufferScale = ImVec2(1.0f / scale, 1.0f / scale);
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    browser_view_vr_keyboard_draw(io.DisplaySize.x, io.DisplaySize.y);
    if (pointer_visible)
    {

        ImDrawList* draw = ImGui::GetForegroundDrawList();
        const ImVec2 cursor(pointer_x, pointer_y);
        const ImU32 accent = pointer_pressed
            ? IM_COL32(255, 187, 92, 255)
            : IM_COL32(91, 190, 255, 255);
        draw->AddCircleFilled(cursor, 11.0f * scale, IM_COL32(4, 9, 18, 220), 24);
        draw->AddCircle(cursor, 10.0f * scale, IM_COL32(245, 249, 255, 250), 24, 2.0f * scale);
        draw->AddCircleFilled(cursor, 3.5f * scale, accent, 16);
        draw->AddLine(ImVec2(cursor.x - 15.0f * scale, cursor.y),
                      ImVec2(cursor.x - 7.0f * scale, cursor.y), accent, 1.5f * scale);
        draw->AddLine(ImVec2(cursor.x + 7.0f * scale, cursor.y),
                      ImVec2(cursor.x + 15.0f * scale, cursor.y), accent, 1.5f * scale);
        draw->AddLine(ImVec2(cursor.x, cursor.y - 15.0f * scale),
                      ImVec2(cursor.x, cursor.y - 7.0f * scale), accent, 1.5f * scale);
        draw->AddLine(ImVec2(cursor.x, cursor.y + 7.0f * scale),
                      ImVec2(cursor.x, cursor.y + 15.0f * scale), accent, 1.5f * scale);
    }
    ImGui::Render();
    if (vr_session_keyboard_begin(kKeyboardWidthPx, kKeyboardHeightPx))
    {

        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        vr_session_keyboard_end();
    }
    ImGui::SetCurrentContext(previous);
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

        manual_control_release();
        manual_control_set_enabled(false);
        vr_session_set_manual_control_scene_active(false);
        vr_session_set_manual_control_cylinder(false, nullptr, nullptr);
        g_manual_selected_hand = -1;
        g_manual_cylinder_initialized = false;
        g_manual_previous_toggle[0] = false;
        g_manual_previous_toggle[1] = false;
        g_manual_blocked = false;
        browser_view_set_capture_visible(browser_view_is_panel_visible());
        end_video_view_drag();
        end_browser_panel_positioning();
        end_keyboard_panel_positioning();
        vr_session_set_keyboard(false, nullptr, nullptr, 0.0f, 0.0f);
        g_previous_left_trigger = false;
        g_previous_right_trigger = false;
        ui_vr_ar_color_sampling_cancel();
        if (g_session_was_running)
        {

            resume_video_after_hidden_menu();

            g_visibility_initialized = false;
            g_panel_pose_initialized = false;
            g_active_pose_is_browser = false;
            g_menu_panel_pose_saved = false;
            g_browser_panel_pose_saved = false;
            g_keyboard_pose_initialized = false;
            g_previous_keyboard_active = false;
            g_flat_perspective_world_orientation_valid = false;
            g_flat_perspective_video_was_loaded = false;
            g_flat_perspective_image_was_loaded = false;
            g_flat_perspective_last_file_name[0] = '\0';
            g_flat_perspective_last_image_path.clear();
            g_flat_image_zoom_scale = 1.0f;
            vr_session_set_flat_perspective_world_orientation(nullptr, false);
            vr_session_reset_image_anchor();
        }

        g_session_was_running = false;

        return;
    }

    if (!g_session_was_running)
    {

        g_panel_visible = false;
        g_panel_pose_initialized = false;
        g_active_pose_is_browser = false;
        g_menu_panel_pose_saved = false;
        g_browser_panel_pose_saved = false;
        g_keyboard_pose_initialized = false;
        g_previous_keyboard_active = false;
        g_keyboard_panel_positioning = false;
        g_keyboard_panel_positioning_hand = -1;
        g_last_keyboard_mouse_down = false;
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
    if (!g_keyboard_context && !create_keyboard_context())
    {

        app_log("vr_ui", "Failed to initialize the independent VR keyboard ImGui context");
    }

    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_context);
    ImGuiIO& io = ImGui::GetIO();

    if (!g_visibility_initialized)
    {

        g_visibility_initialized = true;
        if (g_panel_visible)
        {

            g_panel_pose_initialized = false;
            pause_video_for_visible_menu();
        }
    }

    const bool panel_toggle_pressed = vr_session_consume_panel_toggle();
    const bool keyboard_active_before_input = browser_view_vr_keyboard_active();
    if (panel_toggle_pressed && !keyboard_active_before_input)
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

    const bool pause_action_pressed = vr_session_consume_pause() &&
        !keyboard_active_before_input;
    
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
    const ImageViewerState& current_image_state = image_viewer_get_state();
    const bool image_active = current_image_state.loaded;
    const bool browser_image_owns_current =
        browser_view_vr_manga_reader_owns_current_image();
    const bool browser_manga_reader_active = browser_image_owns_current ||
        (!image_active && browser_page_active && browser_view_vr_manga_auto_view_active());
    const bool keyboard_active = browser_view_vr_keyboard_active();
    if (keyboard_active != g_previous_keyboard_active)
    {

        g_pointer_filter_initialized = false;
        g_pointer_hand_initialized = false;
        g_previous_keyboard_active = keyboard_active;
    }
    switch_active_panel_pose(browser_page_active);
    if (keyboard_active)
        initialize_keyboard_panel_pose();

    if (g_panel_visible)
    {

        ensure_panel_pose_near_head();
        if (browser_page_active && !g_browser_panel_positioning)
            update_browser_panel_facing_viewer();
        save_active_panel_pose();
    }

    VrSessionInputState input = {};
    vr_session_get_input_state(&input);
    manual_control_update(input);

    const VideoFormat current_video_format = video_format_get();
    const MediaPlayerState& current_player_state = media_player_get_state();
    if (vr_session_consume_zoom_reset())
    {

        g_video_view_fov = 90.0f;
        g_flat_image_zoom_scale = 1.0f;
        app_log("vr_ui", "VR media zoom reset to default by thumbstick click");
    }
    static bool image_navigation_armed = true;
    static bool browser_manga_navigation_armed = true;
    const float left_thumbstick_x = std::isfinite(input.left.thumbstick_x)
        ? input.left.thumbstick_x : 0.0f;
    const float right_thumbstick_x = std::isfinite(input.right.thumbstick_x)
        ? input.right.thumbstick_x : 0.0f;
    const float strongest_thumbstick_x =
        std::fabs(left_thumbstick_x) >= std::fabs(right_thumbstick_x)
            ? left_thumbstick_x : right_thumbstick_x;
    if (!browser_manga_reader_active)
    {

        browser_manga_navigation_armed = true;
    }
    else if (browser_view_vr_manga_auto_view_active() &&
             !browser_view_vr_manga_page_ready())
    {

        browser_manga_navigation_armed = false;
    }
    else if (std::fabs(left_thumbstick_x) <= 0.25f &&
             std::fabs(right_thumbstick_x) <= 0.25f)
    {

        browser_manga_navigation_armed = true;
    }
    else if (browser_manga_navigation_armed &&
             std::fabs(strongest_thumbstick_x) >= 0.65f && !keyboard_active)
    {

        if (browser_view_vr_click_manga_page_quadrant(
                strongest_thumbstick_x < 0.0f ? -1 : 1))
        {

            browser_manga_navigation_armed = false;
        }
    }

    if (browser_manga_reader_active)
    {

        image_navigation_armed = true;
    }
    else if (!image_active)
    {

        image_navigation_armed = true;
    }
    else if (std::fabs(left_thumbstick_x) <= 0.25f &&
             std::fabs(right_thumbstick_x) <= 0.25f)
    {

        image_navigation_armed = true;
    }
    else if (image_navigation_armed && std::fabs(strongest_thumbstick_x) >= 0.65f)
    {

        ui_image_navigate(strongest_thumbstick_x < 0.0f ? -1 : 1);
        image_navigation_armed = false;
    }

    const bool flat_perspective_view = image_active ||
        current_video_format.projection == VrProjection::Perspective;
    if (!flat_perspective_view || (!current_player_state.loaded && !image_active))
    {

        g_flat_image_zoom_scale = 1.0f;
    }
    else if (image_active)
    {

        const bool first_image = !g_flat_perspective_image_was_loaded;
        const bool new_image = first_image ||
                               g_flat_perspective_last_image_path != current_image_state.path;
        if (new_image)
        {

            g_flat_image_zoom_scale = 1.0f;
        }
        if (!g_flat_perspective_world_orientation_valid)
        {

            if (anchor_flat_perspective_view_to_head())
            {

                g_flat_perspective_image_was_loaded = true;
                g_flat_perspective_video_was_loaded = false;
                g_flat_perspective_last_image_path = current_image_state.path;
            }
        }
        else
        {

            if (new_image)
            {

                g_flat_perspective_last_image_path = current_image_state.path;
                app_log("vr_ui", "Replacement image kept the existing world-space placement");
            }
            g_flat_perspective_image_was_loaded = true;
            g_flat_perspective_video_was_loaded = false;
            vr_session_set_flat_perspective_world_orientation(g_flat_perspective_world_orientation, true);
        }
    }
    else
    {

        const bool new_video = !g_flat_perspective_video_was_loaded ||
                               std::strcmp(g_flat_perspective_last_file_name,
                                           current_player_state.file_name) != 0;
        if (!g_flat_perspective_world_orientation_valid)
        {

            if (anchor_flat_perspective_view_to_head())
            {

                g_flat_perspective_video_was_loaded = true;
                g_flat_perspective_image_was_loaded = false;
                std::snprintf(g_flat_perspective_last_file_name,
                              sizeof(g_flat_perspective_last_file_name), "%s",
                              current_player_state.file_name);
            }
        }
        else
        {

            if (new_video)
            {

                app_log("vr_ui", "New perspective video kept the existing world-space placement");
            }
            g_flat_perspective_video_was_loaded = true;
            g_flat_perspective_image_was_loaded = false;
            std::snprintf(g_flat_perspective_last_file_name,
                          sizeof(g_flat_perspective_last_file_name), "%s",
                          current_player_state.file_name);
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
    if (keyboard_active)
    {

        update_keyboard_panel_zoom(input, input_dt);
    }

    const bool left_pressed_edge = input.left.trigger_down && !g_previous_left_trigger;
    const bool right_pressed_edge = input.right.trigger_down && !g_previous_right_trigger;
    if (left_pressed_edge) g_active_left_hand = true;
    if (right_pressed_edge) g_active_left_hand = false;
    g_previous_left_trigger = input.left.trigger_down;
    g_previous_right_trigger = input.right.trigger_down;

    const bool ar_sampling_mode = ui_vr_ar_color_sampling_active();
    if (keyboard_active)
    {

        end_video_view_drag();
        end_browser_panel_positioning();
        end_browser_resolution_resize();
        g_browser_pointer_drag_captured = false;
        g_browser_pointer_drag_moved = false;
        g_browser_pointer_drag_hand = -1;
        g_browser_resolution_hover_corner = 0;
        g_pending_scroll_delta = 0.0f;
        g_thumbstick_scroll_active = false;
    }
    browser_view_set_capture_visible(g_panel_visible && browser_page_active && browser_view_is_panel_visible());
    if (!browser_page_active)
    {

        end_browser_panel_positioning();
        end_browser_resolution_resize();
        g_browser_resolution_hover_corner = 0;
    }
    if (ar_sampling_mode && !keyboard_active)
    {

        end_video_view_drag();
        end_browser_panel_positioning();
        end_browser_resolution_resize();
        g_browser_resolution_hover_corner = 0;
        float head_position[3] = {};
        float head_orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const bool head_pose_valid = vr_session_get_head_pose(head_position, head_orientation);
        const float controller_forward[3] = {0.0f, 0.0f, -1.0f};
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

        if (g_panel_visible)
        {

            end_video_view_drag();
        }
        else if (!g_video_view_dragging)
        {

            if (left_pressed_edge)
            {

                begin_video_view_drag(0, input.left, flat_perspective_view);
            }
            else if (right_pressed_edge)
            {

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

                    apply_flat_perspective_drag_delta(yaw_delta, pitch_delta);
                }
                else
                {

                    g_video_view_yaw = wrap_degrees(g_video_view_yaw - yaw_delta);

                    const float pitch_adjustment = current_video_format.stereo == VrStereo::SideBySide
                        ? pitch_delta : -pitch_delta;
                    g_video_view_pitch = std::clamp(g_video_view_pitch + pitch_adjustment, -89.0f, 89.0f);
                }
                g_last_drag_yaw = current_yaw;
                g_last_drag_pitch = current_pitch;
            }
        }
    }

    if (!g_panel_visible && !ar_sampling_mode && !keyboard_active &&
        image_active && !manga_scene_renderer_is_enabled())
    {

        const float left_zoom = std::isfinite(input.left.thumbstick_y) ? input.left.thumbstick_y : 0.0f;
        const float right_zoom = std::isfinite(input.right.thumbstick_y) ? input.right.thumbstick_y : 0.0f;
        const float zoom_input = std::fabs(left_zoom) >= std::fabs(right_zoom) ? left_zoom : right_zoom;
        constexpr float kZoomDeadzone = 0.18f;

        if (std::fabs(zoom_input) > kZoomDeadzone)
        {

            const float magnitude = (std::fabs(zoom_input) - kZoomDeadzone) / (1.0f - kZoomDeadzone);
            const float normalized_zoom = std::copysign(magnitude, zoom_input);
            g_flat_image_zoom_scale = std::clamp(
                g_flat_image_zoom_scale * std::exp(normalized_zoom * static_cast<float>(input_dt * 1.25f)),
                0.25f, 4.0f);
        }
    }
    else if (!g_panel_visible && !ar_sampling_mode && !keyboard_active && !image_active)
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

            g_video_view_fov = std::clamp(
                g_video_view_fov - normalized_zoom * static_cast<float>(input_dt * kZoomRateDegreesPerSecond),
                35.0f, 120.0f);
        }
    }
    vr_session_set_video_view(g_video_view_yaw, g_video_view_pitch, g_video_view_fov);
    vr_session_set_image_zoom(g_flat_image_zoom_scale);

    float left_x = 0.0f;
    float left_y = 0.0f;
    float right_x = 0.0f;
    float right_y = 0.0f;
    bool left_hit = !ar_sampling_mode && (keyboard_active
        ? ray_to_keyboard_panel(input.left, &left_x, &left_y)
        : ray_to_panel(input.left, &left_x, &left_y));
    bool right_hit = !ar_sampling_mode && (keyboard_active
        ? ray_to_keyboard_panel(input.right, &right_x, &right_y)
        : ray_to_panel(input.right, &right_x, &right_y));

    if (g_browser_pointer_drag_captured &&
        (!browser_page_active || !g_panel_visible || ar_sampling_mode))
    {

        g_browser_pointer_drag_captured = false;
        g_browser_pointer_drag_moved = false;
        g_browser_pointer_drag_hand = -1;
        g_suppress_panel_trigger_until_release = true;
    }

    if (g_browser_resolution_dragging)
    {

        g_active_left_hand = (g_browser_resolution_drag_hand == 0);
    }
    else if (g_browser_pointer_drag_captured)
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

    if (keyboard_active && !g_keyboard_panel_positioning && pointer_hit && active_pressed_edge &&
        active_hand->trigger_down && keyboard_grab_bar_hit(raw_pointer_x, raw_pointer_y))
    {

        begin_keyboard_panel_positioning(active_hand_index, *active_hand, raw_pointer_x, raw_pointer_y);
        g_suppress_panel_trigger_until_release = true;
    }

    if (g_keyboard_panel_positioning)
    {

        const VrControllerInputState& placement_hand =
            g_keyboard_panel_positioning_hand == 0 ? input.left : input.right;
        if (!placement_hand.trigger_down || !keyboard_active)
        {

            end_keyboard_panel_positioning();
            g_suppress_panel_trigger_until_release = true;
        }
        else
        {

            update_keyboard_panel_positioning(input, input_dt);
            active_hand_index = g_keyboard_panel_positioning_hand;
            active_hand = active_hand_index == 0 ? &input.left : &input.right;
            g_active_left_hand = active_hand_index == 0;
            left_hit = ray_to_keyboard_panel(input.left, &left_x, &left_y);
            right_hit = ray_to_keyboard_panel(input.right, &right_x, &right_y);
            pointer_hit = active_hand_index == 0 ? left_hit : right_hit;
            raw_pointer_x = active_hand_index == 0 ? left_x : right_x;
            raw_pointer_y = active_hand_index == 0 ? left_y : right_y;
            active_pressed_edge = false;
        }
    }

    g_browser_resolution_hover_corner = browser_page_active && g_panel_visible && !keyboard_active && !ar_sampling_mode &&
        !g_browser_panel_positioning && !g_browser_pointer_drag_captured && pointer_hit
        ? browser_resolution_handle(raw_pointer_x, raw_pointer_y) : 0;

    if (browser_page_active && g_panel_visible && !keyboard_active && !ar_sampling_mode &&
        !g_browser_panel_positioning && !g_browser_pointer_drag_captured && !g_browser_resolution_dragging &&
        pointer_hit && active_pressed_edge && active_hand->trigger_down &&
        g_browser_resolution_hover_corner != 0)
    {

        g_browser_resolution_dragging = true;
        g_browser_resolution_drag_hand = active_hand_index;
        g_browser_resolution_drag_corner = g_browser_resolution_hover_corner;
        g_browser_resolution_drag_start_local_x =
            (raw_pointer_x / panel_canvas_width_px() - 0.5f) * panel_world_width_m();
        g_browser_resolution_drag_start_local_y =
            (0.5f - raw_pointer_y / panel_canvas_height_px()) * panel_world_height_m();
        g_browser_resolution_drag_start_scale = g_browser_resolution_scale;
        g_suppress_panel_trigger_until_release = true;
        app_log("vr_ui", "Browser panel resize started (%s corner, %.2fx)",
                g_browser_resolution_drag_corner < 0 ? "left" : "right",
                g_browser_resolution_scale);
    }

    if (g_browser_resolution_dragging)
    {

        active_hand_index = g_browser_resolution_drag_hand;
        active_hand = active_hand_index == 0 ? &input.left : &input.right;
        active_pressed_edge = active_hand_index == 0 ? left_pressed_edge : right_pressed_edge;

        if (!active_hand->trigger_down || !browser_page_active || !g_panel_visible || ar_sampling_mode)
        {

            end_browser_resolution_resize();
            g_suppress_panel_trigger_until_release = true;
        }
        else
        {

            float resize_x = raw_pointer_x;
            float resize_y = raw_pointer_y;
            if (ray_to_panel(*active_hand, &resize_x, &resize_y, false, true))
            {

                const float resize_local_x =
                    (resize_x / panel_canvas_width_px() - 0.5f) * panel_world_width_m();
                const float resize_local_y =
                    (0.5f - resize_y / panel_canvas_height_px()) * panel_world_height_m();
                const float outward_x = (resize_local_x - g_browser_resolution_drag_start_local_x) *
                    static_cast<float>(g_browser_resolution_drag_corner);
                const float outward_y = g_browser_resolution_drag_start_local_y - resize_local_y;
                const float outward_distance = (outward_x + outward_y) * 0.70710678f;
                const float requested_scale = std::clamp(
                    g_browser_resolution_drag_start_scale + outward_distance / kBrowserResolutionDragDistanceMeters,
                    kBrowserResolutionMinScale, kBrowserPanelMaxScale);
                const float stepped_scale = std::clamp(
                    std::round(requested_scale / kBrowserResolutionStep) * kBrowserResolutionStep,
                    kBrowserResolutionMinScale, kBrowserPanelMaxScale);
                const float previous_canvas_width = panel_canvas_width_px();
                const float previous_canvas_height = panel_canvas_height_px();

                if (std::fabs(stepped_scale - g_browser_resolution_scale) >= 0.001f)
                {

                    g_browser_resolution_scale = stepped_scale;
                    g_pointer_filter_initialized = false;
                    g_pointer_fast_motion_was_active = false;
                    g_pointer_catchup_active = false;
                    app_log("vr_ui", "Browser VR panel scale set to %.2fx (framebuffer %dx%d)",
                            g_browser_resolution_scale,
                            static_cast<int>(std::lround(kPanelWidthPx *
                                std::min(g_browser_resolution_scale, kBrowserFramebufferMaxScale))),
                            static_cast<int>(std::lround(kPanelHeightPx *
                                std::min(g_browser_resolution_scale, kBrowserFramebufferMaxScale))));
                }
                float updated_pointer_x = resize_x;
                float updated_pointer_y = resize_y;
                if (ray_to_panel(*active_hand, &updated_pointer_x, &updated_pointer_y, false, true))
                {

                    raw_pointer_x = updated_pointer_x;
                    raw_pointer_y = updated_pointer_y;
                }
                else
                {

                    raw_pointer_x = resize_x / previous_canvas_width * panel_canvas_width_px();
                    raw_pointer_y = resize_y / previous_canvas_height * panel_canvas_height_px();
                }
                pointer_hit = true;
            }
        }
    }

    if (browser_page_active && g_panel_visible && !keyboard_active && !ar_sampling_mode && !g_browser_resolution_dragging &&
        !g_browser_panel_positioning && pointer_hit && active_pressed_edge && active_hand->trigger_down &&
        browser_panel_position_handle(raw_pointer_x, raw_pointer_y))
    {

        begin_browser_panel_positioning(active_hand_index, *active_hand, raw_pointer_x, raw_pointer_y);
        g_suppress_panel_trigger_until_release = true;
    }

    if (g_browser_panel_positioning && !g_browser_resolution_dragging)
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

    if (browser_page_active && g_panel_visible && !keyboard_active && !ar_sampling_mode && !g_browser_resolution_dragging &&
        !g_browser_panel_positioning && !g_suppress_panel_trigger_until_release &&
        !g_browser_pointer_drag_captured && pointer_hit && active_pressed_edge &&
        active_hand->trigger_down)
    {

        g_browser_pointer_drag_captured = true;
        g_browser_pointer_drag_moved = false;
        g_browser_pointer_drag_hand = active_hand_index;
        g_browser_pointer_drag_x = raw_pointer_x;
        g_browser_pointer_drag_y = raw_pointer_y;
        g_browser_pointer_drag_start_x = raw_pointer_x;
        g_browser_pointer_drag_start_y = raw_pointer_y;
        app_log("vr_ui", "Browser pointer press captured (%s controller)",
                active_hand_index == 0 ? "left" : "right");
    }

    if (!keyboard_active && g_browser_pointer_drag_captured)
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
            const float drag_dx = drag_x - g_browser_pointer_drag_start_x;
            const float drag_dy = drag_y - g_browser_pointer_drag_start_y;
            const float drag_threshold_pixels = std::max(
                8.0f, kBrowserPointerDragActivationDistanceMeters *
                    panel_canvas_width_px() / panel_world_width_m());
            if (!g_browser_pointer_drag_moved &&
                drag_dx * drag_dx + drag_dy * drag_dy >=
                    drag_threshold_pixels * drag_threshold_pixels)
            {

                g_browser_pointer_drag_moved = true;
                app_log("vr_ui", "Browser pointer drag activated after %.1f logical pixels",
                        std::sqrt(drag_dx * drag_dx + drag_dy * drag_dy));
            }
        }
        raw_pointer_x = g_browser_pointer_drag_x;
        raw_pointer_y = g_browser_pointer_drag_y;
        pointer_hit = g_panel_visible;
    }

    const bool hand_changed = g_pointer_hand_initialized &&
                              (g_last_pointer_left_hand != g_active_left_hand);
    g_pointer_hand_initialized = true;
    g_last_pointer_left_hand = g_active_left_hand;
    
    if (!pointer_hit || (!keyboard_active && !g_panel_visible))
    {

        g_pointer_filter_initialized = false;
        g_pointer_fast_motion_was_active = false;
        g_pointer_catchup_active = false;
    }
    else if (g_browser_pointer_drag_captured && g_browser_pointer_drag_moved &&
             browser_page_active && !keyboard_active)
    {

        g_smoothed_pointer_x = raw_pointer_x;
        g_smoothed_pointer_y = raw_pointer_y;
        g_last_raw_pointer_x = raw_pointer_x;
        g_last_raw_pointer_y = raw_pointer_y;
        g_pointer_fast_motion_was_active = false;
        g_pointer_catchup_active = false;
        g_pointer_filter_initialized = true;
    }
    else if (!g_pointer_filter_initialized || hand_changed)
    {

        g_smoothed_pointer_x = raw_pointer_x;
        g_smoothed_pointer_y = raw_pointer_y;
        g_last_raw_pointer_x = raw_pointer_x;
        g_last_raw_pointer_y = raw_pointer_y;
        g_pointer_fast_motion_was_active = false;
        g_pointer_catchup_active = false;
        g_pointer_filter_initialized = true;
    }
    else
    {

        const float raw_dx = raw_pointer_x - g_last_raw_pointer_x;
        const float raw_dy = raw_pointer_y - g_last_raw_pointer_y;
        const float raw_motion_distance = std::sqrt(raw_dx * raw_dx + raw_dy * raw_dy);
        const bool fast_motion_active = raw_motion_distance >= 180.0f * static_cast<float>(input_dt);
        g_last_raw_pointer_x = raw_pointer_x;
        g_last_raw_pointer_y = raw_pointer_y;

        if (fast_motion_active)
        {

            g_pointer_fast_motion_was_active = true;
            g_pointer_catchup_active = false;
        }
        else if (g_pointer_fast_motion_was_active)
        {

            g_pointer_fast_motion_was_active = false;
            g_pointer_catchup_active = true;
        }

        const float dx = raw_pointer_x - g_smoothed_pointer_x;
        const float dy = raw_pointer_y - g_smoothed_pointer_y;
        const float distance = std::sqrt(dx * dx + dy * dy);

        if (g_pointer_catchup_active && distance <= 2.0f)
        {

            g_pointer_catchup_active = false;
        }

        if (distance >= 0.45f)
        {

            const float time_constant = g_pointer_catchup_active ? 0.004f : 0.030f;
            const float alpha = 1.0f - std::exp(-static_cast<float>(input_dt) / time_constant);
            g_smoothed_pointer_x += dx * alpha;
            g_smoothed_pointer_y += dy * alpha;
        }
    }
    if (browser_page_active && g_panel_visible && !keyboard_active && pointer_hit &&
        active_pressed_edge && active_hand->trigger_down && !g_suppress_panel_trigger_until_release &&
        !g_browser_panel_positioning && !g_browser_resolution_dragging)
    {

        const float pointer_offset_x = raw_pointer_x - g_smoothed_pointer_x;
        const float pointer_offset_y = raw_pointer_y - g_smoothed_pointer_y;
        const float pointer_offset = std::sqrt(
            pointer_offset_x * pointer_offset_x + pointer_offset_y * pointer_offset_y);
        app_log("vr_ui", "Browser click pointer aligned to ray: raw=(%.1f, %.1f) smoothed=(%.1f, %.1f) offset=%.1f px",
                raw_pointer_x, raw_pointer_y, g_smoothed_pointer_x, g_smoothed_pointer_y,
                pointer_offset);
        g_smoothed_pointer_x = raw_pointer_x;
        g_smoothed_pointer_y = raw_pointer_y;
        g_last_raw_pointer_x = raw_pointer_x;
        g_last_raw_pointer_y = raw_pointer_y;
        g_pointer_fast_motion_was_active = false;
        g_pointer_catchup_active = false;
    }

    const float pointer_x = g_smoothed_pointer_x;
    const float pointer_y = g_smoothed_pointer_y;
    const bool mouse_down = !keyboard_active && g_panel_visible && pointer_hit && active_hand->trigger_down &&
                            !g_suppress_panel_trigger_until_release && !g_browser_panel_positioning &&
                            !g_browser_resolution_dragging;

    if (g_panel_visible && pointer_hit && !keyboard_active)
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

    if (g_keyboard_context)
    {

        ImGui::SetCurrentContext(g_keyboard_context);
        ImGuiIO& keyboard_io = ImGui::GetIO();
        if (keyboard_active && pointer_hit && !keyboard_grab_bar_hit(pointer_x, pointer_y))
            keyboard_io.AddMousePosEvent(pointer_x, pointer_y);
        else
            keyboard_io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        const bool keyboard_mouse_down = keyboard_active && pointer_hit && active_hand->trigger_down &&
            !g_keyboard_panel_positioning && !keyboard_grab_bar_hit(pointer_x, pointer_y) &&
            !g_suppress_panel_trigger_until_release;
        if (keyboard_mouse_down != g_last_keyboard_mouse_down)
        {

            keyboard_io.AddMouseButtonEvent(0, keyboard_mouse_down);
            g_last_keyboard_mouse_down = keyboard_mouse_down;
        }
        ImGui::SetCurrentContext(g_context);
    }

    if (g_browser_pointer_drag_captured && !active_hand->trigger_down)
    {

        app_log("vr_ui", "Browser pointer drag released");
        g_browser_pointer_drag_captured = false;
        g_browser_pointer_drag_moved = false;
        g_browser_pointer_drag_hand = -1;
    }

    constexpr float kScrollDeadzone = 0.22f;
    constexpr float kScrollRate = 18.0f;
    const float raw_scroll = active_hand->thumbstick_y;
    const float raw_scroll_magnitude = std::fabs(raw_scroll);
    const bool main_menu_bookmarks_hovered =
        ui_vr_main_menu_bookmarks_scroll_area_contains(pointer_x, pointer_y);
    const bool scroll_active = (browser_page_active || main_menu_bookmarks_hovered) &&
                               !keyboard_active && g_panel_visible && pointer_hit &&
                               !g_browser_panel_positioning &&
                               !g_browser_pointer_drag_captured && !g_browser_resolution_dragging &&
                               std::isfinite(raw_scroll) &&
                               raw_scroll_magnitude > kScrollDeadzone;
    if (scroll_active)
    {

        const float normalized_magnitude =
            (raw_scroll_magnitude - kScrollDeadzone) / (1.0f - kScrollDeadzone);
        const float normalized_scroll = std::copysign(normalized_magnitude, raw_scroll);
        const float delta = normalized_scroll * static_cast<float>(input_dt * kScrollRate);
        g_pending_scroll_delta = std::clamp(g_pending_scroll_delta + delta, -1.5f, 1.5f);
    }
    else
    {

        g_pending_scroll_delta = 0.0f;
    }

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
                         panel_world_width_m(), panel_world_height_m());
    vr_session_set_keyboard(keyboard_active, g_keyboard_position, g_keyboard_orientation,
                            keyboard_world_width_m(), keyboard_world_height_m());
    if (keyboard_active && g_keyboard_context)
        render_keyboard_overlay(input_dt, pointer_hit, pointer_x, pointer_y,
                                active_hand->trigger_down && !g_keyboard_panel_positioning);
    if (!g_panel_visible)
    {

        ImGui::SetCurrentContext(previous);
        return;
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
    const float panel_layout_scale = browser_page_active ? g_browser_resolution_scale : 1.0f;
    const float panel_resolution_scale = 1.0f;
    const float panel_framebuffer_scale = panel_resolution_scale / panel_layout_scale;
    const int panel_render_width = static_cast<int>(std::lround(kPanelWidthPx * panel_resolution_scale));
    const int panel_render_height = static_cast<int>(std::lround(kPanelHeightPx * panel_resolution_scale));
    const float panel_display_width = static_cast<float>(kPanelWidthPx) * panel_layout_scale;
    const float panel_display_height = static_cast<float>(kPanelHeightPx) * panel_layout_scale;
    io.DisplaySize = ImVec2(panel_display_width, panel_display_height);
    io.DisplayFramebufferScale = ImVec2(panel_framebuffer_scale, panel_framebuffer_scale);

    if (std::fabs(g_pending_scroll_delta) > 0.0001f)
    {

        io.AddMouseWheelEvent(0.0f, g_pending_scroll_delta);
    }

    g_pending_scroll_delta = 0.0f;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    ui_vr_panel_draw(panel_display_width, panel_display_height);
    
    if (ui_vr_panel_consume_play_request())
    {

        g_panel_visible = false;

        resume_video_after_hidden_menu();
        vr_session_set_panel(false, g_panel_position, g_panel_orientation,
                             panel_world_width_m(), panel_world_height_m());
        app_log("vr_ui", "Play selected; video resumed and VR panel hidden");
    }
    
    if (browser_page_active && g_panel_visible && !keyboard_active)
    {

        draw_browser_resolution_handles();
    }

    if (pointer_hit && !keyboard_active)
    {

        ImDrawList* foreground = ImGui::GetForegroundDrawList();
        const ImVec2 cursor(pointer_x, pointer_y);
        foreground->AddCircleFilled(cursor, 5.0f, IM_COL32(255, 255, 255, 230), 20);
        foreground->AddCircle(cursor, 10.0f, IM_COL32(18, 22, 30, 240), 24, 2.0f);
    }

    ImGui::Render();

    if (vr_session_panel_begin(panel_render_width, panel_render_height))
    {

        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        vr_session_panel_end();
        g_last_render = frame_start;
        
        if (!g_logged_active)
        {

            g_logged_active = true;
            app_log("vr_ui", "VR panel active: %dx%d px at %.2fx framebuffer scale, %.2fx%.3f m at (%.2f, %.2f, %.2f)",
                    panel_render_width, panel_render_height, panel_resolution_scale,
                    panel_world_width_m(), panel_world_height_m(),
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

    manual_control_release();
    manual_control_set_enabled(false);
    g_browser_pointer_drag_captured = false;
    g_browser_pointer_drag_moved = false;
    g_browser_pointer_drag_hand = -1;
    vr_session_set_manual_control_scene_active(false);
    vr_session_set_manual_control_cylinder(false, nullptr, nullptr);
    g_manual_selected_hand = -1;
    g_manual_cylinder_initialized = false;
    g_manual_previous_toggle[0] = false;
    g_manual_previous_toggle[1] = false;
    g_manual_blocked = false;
    resume_video_after_hidden_menu();
    g_visibility_initialized = false;
    g_session_was_running = false;
    g_panel_pose_initialized = false;
    end_browser_panel_positioning();
    end_browser_resolution_resize();
    g_browser_resolution_hover_corner = 0;
    g_active_pose_is_browser = false;
    g_menu_panel_pose_saved = false;
    g_browser_panel_pose_saved = false;
    g_keyboard_pose_initialized = false;
    g_previous_keyboard_active = false;
    end_keyboard_panel_positioning();
    g_last_keyboard_mouse_down = false;
    vr_session_set_keyboard(false, nullptr, nullptr, 0.0f, 0.0f);

    if (!g_context && !g_keyboard_context)
    {

        return;
    }

    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGuiContext* context = g_context;
    ImGuiContext* keyboard_context = g_keyboard_context;
    g_context = nullptr;
    g_keyboard_context = nullptr;
    g_pointer_filter_initialized = false;
    g_pointer_hand_initialized = false;
    g_thumbstick_scroll_active = false;
    g_pending_scroll_delta = 0.0f;
    end_video_view_drag();
    if (keyboard_context)
    {

        ImGui::SetCurrentContext(keyboard_context);
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext(keyboard_context);
    }
    if (context)
    {

        ImGui::SetCurrentContext(context);
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext(context);
    }
    ImGui::SetCurrentContext(previous == context || previous == keyboard_context ? nullptr : previous);
}