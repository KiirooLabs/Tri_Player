#ifndef TRI_PLAYER_VIDEO_FORMAT_H
#define TRI_PLAYER_VIDEO_FORMAT_H

#include <filesystem>
#include <string>

// How the frames of the current video are laid out. Used by the Video Settings panel, by the
// automatic detection that runs for each file in VR mode, and by the PowerShot analysis, which
// only looks at one eye of a stereo video.
//
// Everything here is touched only from the UI thread.

enum class VrProjection
{
    Perspective = 0,      // flat picture (2D or flat 3D)
    Fisheye,
    Equirectangular,
    Cubemap,
};

enum class VrStereo
{
    Mono = 0,
    SideBySide,           // left eye in the left half, right eye in the right half
    TopBottom,            // left eye in the top half, right eye in the bottom half
};

enum class VrAspect
{
    Auto = 0,             // from the video (per eye) dimensions
    StandardHD,           // 16:9
    Wide,                 // 21:9
};

struct VideoFormat
{
    VrProjection projection = VrProjection::Equirectangular;
    VrStereo stereo = VrStereo::Mono;
    VrAspect aspect = VrAspect::Auto;
    int fov_degrees = 0;  // 0 = automatic (180 for fisheye/equirectangular unless stated otherwise)
};

bool operator==(const VideoFormat& a, const VideoFormat& b);
bool operator!=(const VideoFormat& a, const VideoFormat& b);

// Normalized rectangle inside the video frame, origin at the top-left of the picture.
struct VideoRegion
{
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
};

// Integer pixel rectangle, origin top-left, x1/y1 exclusive.
struct PixelRect
{
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
};

enum class VideoFormatSource
{
    Default = 0,          // no hints recognised: equirectangular plus the selected stereo default
    FileName,
    Resolution,           // guessed from the frame size only
};

struct VideoFormatDetection
{
    VideoFormat format;
    VideoFormatSource source = VideoFormatSource::Default;
    std::string reason;   // short human readable explanation shown in the panel
};

// Pure functions (no global state), unit-testable.
// width/height may be 0 when the video has not reported its size yet; then only the file name is used.
VideoFormatDetection video_format_detect(const std::string& file_name_utf8, int width, int height,
                                          bool default_mono = false);
// The part of the frame PowerShot analysis should look at: the left eye (left half for
// side-by-side, top half for top-bottom), or the whole frame for mono.
VideoRegion video_format_analysis_region(const VideoFormat& format);

// Where PowerShot analysis reads inside a render target of target_w x target_h that shows the video
// aspect-fit and centred (as mpv draws it): the whole target for mono video (exactly the old
// behaviour) or when sizes are unknown, otherwise the left eye cut out of the video's rectangle.
// The video's top row is at row 0 of the target (see media_player.cpp).
PixelRect video_format_analysis_rect(const VideoFormat& format, int video_w, int video_h,
                                     int target_w, int target_h);

const char* video_format_projection_name(VrProjection projection);
const char* video_format_stereo_name(VrStereo stereo);
const char* video_format_aspect_name(VrAspect aspect);
std::string video_format_describe(const VideoFormat& format);

// ---- Current format (global, UI thread only) ----
VideoFormat video_format_get(void);
void video_format_set(const VideoFormat& format);   // manual change from the panel
bool video_format_vr_mode(void);
void video_format_set_vr_mode(bool enabled);
bool video_format_auto_detect(void);
void video_format_set_auto_detect(bool enabled);
// Session-only fallback for files without an explicit stereo-layout hint. When enabled, they
// default to Mono + Perspective; when disabled, they default to Side-by-Side + Equirectangular.
// Starts disabled on every launch. Explicit filename projection/layout hints still take precedence.
bool video_format_default_mono(void);
void video_format_set_default_mono(bool enabled);
const std::string& video_format_status(void);       // last detection explanation

// Call when a new video is opened, and every UI frame with the current player size.
void video_format_on_file_opened(const std::filesystem::path& path);
void video_format_update(bool video_loaded, int width, int height);
// Re-run detection for the current file (the "Detect again" button).
void video_format_redetect(void);

#endif
