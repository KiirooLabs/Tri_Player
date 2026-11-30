/*
 * ui/vr_ui.h - Floating headset UI controller and its dedicated ImGui context.
 *
 * DESIGN / WHY THIS IS NOT DRAWN IN THE DESKTOP IMGUI CONTEXT
 * ----------------------------------------------------------
 * The VR panel is rendered into an OpenXR swapchain image and submitted as a quad
 * layer in the headset. It has different target dimensions, frame timing, and input
 * pose than the desktop window, so it owns a second ImGui context rather than reusing
 * the desktop context while both surfaces are active. The actual OpenXR swapchain and
 * quad submission remain owned by vr_session; this module handles panel UI, pose, and
 * interaction logic.
 *
 * vr_ui_render()
 *   Updates controller-driven panel behavior, creates/uses the panel ImGui context,
 *   draws the floating Browser/menu/playback UI into the acquired OpenXR panel image,
 *   and submits the resulting quad pose through vr_session. It should be called once
 *   per app frame before the desktop ImGui NewFrame, so the two ImGui contexts do not
 *   overlap in their NewFrame/Render lifecycles. It does nothing when the headset
 *   session is not ready to present.
 *
 * vr_ui_shutdown()
 *   Destroys the VR panel's ImGui context and its local UI resources. Call before the
 *   desktop ImGui backends/context are shut down and while the required GL context is
 *   still valid.
 *
 * IMPLEMENTATION BOUNDARIES
 * ------------------------
 * Panel positioning, facing, controller-ray interaction, video-view drag/zoom, and
 * headset/menu pause coordination live in vr_ui.cpp. OpenXR view/controller sampling
 * and swapchain ownership live in vr_session; shared controls/style live in ui_desktop.
 * Keep those responsibilities separated rather than moving runtime or device ownership
 * into the panel renderer.
 */
#ifndef TRI_PLAYER_VR_UI_H
#define TRI_PLAYER_VR_UI_H

void vr_ui_render(void);
void vr_ui_shutdown(void);

#endif
