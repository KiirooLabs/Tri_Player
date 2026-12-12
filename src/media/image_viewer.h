/*
 * media/image_viewer.h - Independent still-image decoding and OpenGL texture ownership.
 *
 * ImageViewerState describes the currently opened still image. The image viewer owns
 * its decoded OpenGL texture; callers may sample the texture but must not delete it.
 *
 * All image decoding and texture operations run on the application/render thread
 * while its OpenGL context is current. The module does not initialize or call libmpv.
 */
#ifndef TRI_PLAYER_IMAGE_VIEWER_H
#define TRI_PLAYER_IMAGE_VIEWER_H

#include <filesystem>

struct ImageViewerState
{
    bool loaded = false;
    int width = 0;
    int height = 0;
    unsigned int texture = 0;
    std::filesystem::path path;
};

bool image_viewer_open(const std::filesystem::path& path);
void image_viewer_close(void);
void image_viewer_shutdown(void);
const ImageViewerState& image_viewer_get_state(void);

#endif
