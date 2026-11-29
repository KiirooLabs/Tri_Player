#ifndef TRI_PLAYER_VR_UI_H
#define TRI_PLAYER_VR_UI_H

// Floating VR UI panel. Owns a second Dear ImGui context that is drawn into an OpenXR swapchain
// image and shown as a quad layer in the headset. Same thread rule as the rest of the UI: call
// from the thread that owns the OpenGL context.

// Call once per app frame, BEFORE the desktop ImGui NewFrame. Does nothing unless the headset
// session is running.
void vr_ui_render(void);

// Frees the panel's ImGui context. Call before the desktop ImGui backends are shut down.
void vr_ui_shutdown(void);

#endif
