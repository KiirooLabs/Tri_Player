#ifndef TRI_PLAYER_UI_DESKTOP_H
#define TRI_PLAYER_UI_DESKTOP_H

#include <GLFW/glfw3.h>

void ui_desktop_render(GLFWwindow* window);

// Shared ImGui style/colors; applied to the desktop context and to the VR panel context.
void ui_apply_style(void);

// Apply the persisted desktop GUI scale while the desktop ImGui context is current, before NewFrame.
void ui_desktop_apply_scale(void);

// Scale a desktop-only fixed UI dimension (used by the Devices window).
float ui_desktop_scale_value(float value);

// Draws the persistent playback bar and any docked Main Menu / Video Settings overlay into the
// VR panel's ImGui context. Must be called between NewFrame and Render of that context.
void ui_vr_panel_draw(float width, float height);
// True while the floating VR quad is presenting the Browser page.
bool ui_vr_browser_page_active(void);
// True once when the VR panel's Play button changes a paused video to playing.
bool ui_vr_panel_consume_play_request(void);

// AR background sampling state shared with the OpenXR controller-input loop.
bool ui_vr_ar_color_sampling_active(void);
void ui_vr_ar_color_sampling_record(const float rgb[3], float color_radius);
void ui_vr_ar_color_sampling_note_invalid(void);
void ui_vr_ar_color_sampling_cancel(void);
int ui_vr_ar_color_sampling_progress(void);

#endif
