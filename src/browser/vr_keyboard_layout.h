/*
 * browser/vr_keyboard_layout.h - Shared dimensions for the in-app VR keyboard.
 *
 * Defines the keyboard's logical drawing canvas and its physical world-space
 * width. The VR keyboard renderer and Browser interaction code use these same
 * values so hit testing, layout scaling, and the OpenXR panel geometry agree.
 *
 * world_height_m is derived from the canvas aspect ratio; update the canvas
 * dimensions or world width together rather than independently adjusting the
 * physical height and introducing a distorted keyboard surface.
 */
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
