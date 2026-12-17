/*
 * media/manga_scene_renderer.h - Depth-layered manga presentation for OpenXR.
 *
 * DESIGN / ROLE IN THE MANGA 2.5D PIPELINE
 * ----------------------------------------
 * The Browser/image-viewer path supplies an original manga page and the
 * 16-bit depth image produced by the external Depth Anything V2 worker. This
 * module turns that pair into alpha-masked image layers and renders the layers
 * as separated planes in the headset. It owns the scene textures and its
 * shader/vertex resources; it does not run inference or own the OpenXR session.
 *
 * SCENE LIFETIME AND CONTROLS
 * ---------------------------
 * manga_scene_renderer_open(source_path, depth_path)
 *   Loads the source and depth images, builds the layered scene, and associates
 *   it with source_path so callers can avoid reopening the same page. Returns
 *   false when the images cannot be decoded or the scene cannot be prepared.
 *
 * manga_scene_renderer_close()
 *   Releases the current scene and its layer textures. Call when the displayed
 *   source page changes or when the 2.5D scene is no longer needed.
 *
 * manga_scene_renderer_shutdown()
 *   Closes the scene and releases renderer-wide shader/vertex resources. Call
 *   during application teardown while the OpenGL context is still available.
 *
 * The has_scene(), is_open_for_source(), and is_enabled() functions expose
 * scene state. set_enabled() selects layered 2.5D or flat-image presentation;
 * set_depth_strength() clamps the separation amount to the renderer's supported
 * range. The getter functions return the current state for UI controls.
 *
 * PER-EYE RENDERING
 * -----------------
 * manga_scene_renderer_render_openxr_eye() renders the prepared layers for one
 * OpenXR eye. The caller supplies output dimensions, eye and world-anchor poses,
 * projection tangents, and whether the target uses alpha blending. The supplied
 * pose arrays contain XYZ position and XYZW quaternion orientation values.
 *
 * manga_scene_renderer_render_flat_openxr_eye() draws a caller-owned source
 * texture as a single plane using the same eye/anchor projection path. It is the
 * flat-image counterpart when no layered scene should be rendered.
 *
 * THREADING / GRAPHICS CONTRACT
 * -----------------------------
 * Scene creation, texture upload, rendering, and shutdown use WIC/OpenGL
 * resources. Call these operations on the thread that owns the active OpenGL
 * context; do not call the renderer from the depth-inference worker or a UI
 * background thread. OpenXR tracking and swapchain ownership remain in
 * vr_session.cpp.
 */
#ifndef TRI_PLAYER_MANGA_SCENE_RENDERER_H
#define TRI_PLAYER_MANGA_SCENE_RENDERER_H

#include <filesystem>

bool manga_scene_renderer_open(const std::filesystem::path& source_path,
                               const std::filesystem::path& depth_path);
void manga_scene_renderer_close(void);
void manga_scene_renderer_shutdown(void);
bool manga_scene_renderer_has_scene(void);
bool manga_scene_renderer_is_open_for_source(const std::filesystem::path& source_path);
bool manga_scene_renderer_is_enabled(void);
void manga_scene_renderer_set_enabled(bool enabled);
float manga_scene_renderer_get_depth_strength(void);
void manga_scene_renderer_set_depth_strength(float strength);
bool manga_scene_renderer_render_openxr_eye(int output_width,
                                             int output_height,
                                             const float eye_position[3],
                                             const float eye_orientation_xyzw[4],
                                             const float anchor_position[3],
                                             const float anchor_orientation_xyzw[4],
                                             float tan_left,
                                             float tan_right,
                                             float tan_down,
                                             float tan_up,
                                             bool alpha_blend_enabled,
                                             bool preserve_existing_content);
bool manga_scene_renderer_render_flat_openxr_eye(unsigned int source_texture,
                                                  int source_width,
                                                  int source_height,
                                                  int output_width,
                                                  int output_height,
                                                  const float eye_position[3],
                                                  const float eye_orientation_xyzw[4],
                                                  const float anchor_position[3],
                                                  const float anchor_orientation_xyzw[4],
                                                  float tan_left,
                                                  float tan_right,
                                                  float tan_down,
                                                  float tan_up,
                                                  float zoom_scale,
                                                  bool alpha_blend_enabled,
                                                  bool preserve_existing_content);

#endif
