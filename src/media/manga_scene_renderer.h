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
                                             bool alpha_blend_enabled);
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
                                                  bool alpha_blend_enabled);

#endif
