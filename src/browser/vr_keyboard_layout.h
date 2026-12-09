#ifndef TRI_PLAYER_VR_KEYBOARD_LAYOUT_H
#define TRI_PLAYER_VR_KEYBOARD_LAYOUT_H

namespace browser_vr_keyboard_layout
{
constexpr int canvas_width_px = 1600;
constexpr int canvas_height_px = 520;
constexpr float world_width_m = 1.70f;
constexpr float world_height_m = world_width_m * static_cast<float>(canvas_height_px) /
                                  static_cast<float>(canvas_width_px);
}

#endif
