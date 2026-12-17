#ifndef TRI_PLAYER_VR_CONTROLLER_MODELS_H
#define TRI_PLAYER_VR_CONTROLLER_MODELS_H

#if defined(_WIN32)
#ifndef XR_USE_PLATFORM_WIN32
#define XR_USE_PLATFORM_WIN32
#endif
#include <openxr/openxr.h>

bool vr_controller_models_initialize(XrInstance instance, XrSession session,
                                     XrSpace base_space, const XrPath hand_paths[2]);
void vr_controller_models_shutdown(void);
void vr_controller_models_mark_dirty(void);
void vr_controller_models_set_manual_hand(int hand);
void vr_controller_models_update(XrSpace base_space, XrTime display_time,
                                 bool actions_synced);
void vr_controller_models_render(const XrView& view, int width, int height, bool depth_test,
                                 bool left_hand_connected, bool right_hand_connected);
bool vr_controller_models_enabled(void);
#endif

#endif
